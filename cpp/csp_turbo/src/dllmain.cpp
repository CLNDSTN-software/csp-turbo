#include "pw_block_render.hpp"
#include "hook_x64.hpp"
#include "config_and_stats.hpp"
#include "worker_pool.hpp"
#include "swap_lz4.hpp"
#include "swap_fast_zlib.hpp"
#include "swap_memory_turbo.hpp"
#include "ux_d2d_cache.hpp"
#include "sqlite_turbo.hpp"
#include "hotspot_profiler.hpp"
#include "bilinear_avx2.hpp"
#include "ui_turbo_engines.hpp"
#include "turbo_sounds.hpp"
#include "composite_tile_cache.hpp"
#include "anim_preview_turbo.hpp"
#include "freeze_killers_v27.hpp"
#include "turbo_renderer.hpp"
#include "turbo_preferences_ui.hpp"
#include "auto_tool_switch.hpp"
#include "running_file_history.hpp"
#include "clip_save_turbo.hpp"
#include "startup_and_io_turbo.hpp"
#include "gl_state_turbo.hpp"
#include "file_load_turbo.hpp"
#include "turbo_features_panel.hpp"
#include "smooth_viewport.hpp"
#include "canvas_mt_turbo.hpp"
#include "playback_scrub_turbo.hpp"
#include "redo_recovery_turbo.hpp"
#include "timeline_temp_loop.hpp"
#include "timeline_folder_click_turbo.hpp"
#include "csp_smart_fill.hpp"
#include "wave_b_turbo.hpp"
#include "timeline_cel_cache.hpp"
#include "viewport_bilinear_scanline.hpp"
#include "expanded_auto_actions.hpp"
#include "composition_host.hpp"
#include "d3d11_flip_presenter.hpp"
#include "timeline_gpu/timeline_gpu.hpp"
#include "gpu_playback_renderer.hpp"
#include "guide_layer_cache.hpp"
#include "stylus_input_turbo.hpp"
#include "layer_select_popup.hpp"
#include "command_bar_groups.hpp"
#include "shift_line_pressure.hpp"
#include "brush_size_lock.hpp"
#include "vertical_panel_dock.hpp"
#include "autobench_harness.hpp"
#include "version_and_trace.hpp"
#include "empty_layer_eye.hpp"
#include "csp_tool_vdata_resolver.hpp"
#include "hot_reload.hpp"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cwchar>
#include <mutex>
#include <unordered_set>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <intrin.h>
#include <timeapi.h>

namespace csp_turbo {

static constexpr const char* kExpectedExeSha256 =
    "7bc7853a7d059cf523db43dafbf533db8b2c8904f79eec1a4096093a3552dab7";

// Verified RVAs & exact branch-free, RIP-free prologue bytes from CLIPStudioPaint.exe (SHA-256 6a80a8ff...)
static constexpr uint64_t kRvaPWBlockRender = 0x3498C90ULL;
static constexpr uint8_t  kPrologueBlockRender[15] = {
    0x40, 0x53, 0x48, 0x83, 0xEC, 0x40, 0x8B, 0x81, 0x98, 0x00, 0x00, 0x00, 0x48, 0x8B, 0xD9
};

static constexpr uint64_t kRvaSwapCompress = 0x34F02C0ULL;
static constexpr uint8_t  kPrologueSwapCompress[14] = {
    0x40, 0x55, 0x56, 0x41, 0x56, 0x48, 0x83, 0xEC, 0x50, 0x48, 0x83, 0x79, 0x08, 0x00
};

static constexpr uint64_t kRvaSwapDecompress = 0x34F0350ULL;
static constexpr uint8_t  kPrologueSwapDecompress[15] = {
    0x48, 0x89, 0x6C, 0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18, 0x48, 0x89, 0x7C, 0x24, 0x20
};

// v3.5.43 Engine 57 (Experimental): Byte-for-Byte Identical .clip Save Turbo (PWZLib::DeflateCore @ 0x143415F20) - 19B branch-free, RIP-free
static constexpr uint64_t kRvaPWZLibDeflateCore = 0x34A7B90ULL;
static constexpr uint8_t  kProloguePWZLibDeflateCore[19] = {
    0x40, 0x53, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x81, 0xEC, 0x70, 0x01, 0x00, 0x00
};

static constexpr uint64_t kRvaTimelineStart = 0x30EF3B0ULL;
static constexpr uint8_t  kPrologueTimelineStart[15] = {
    0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18, 0x57, 0x48, 0x83, 0xEC, 0x30
};

static constexpr uint64_t kRvaTimelineDtor = 0x30EEA90ULL;
static constexpr uint8_t  kPrologueTimelineDtor[15] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10, 0x57, 0x48, 0x83, 0xEC, 0x20
};

// v3.7.2: PWTimeLinePlayer::StopThread (called by both Stop @ 0x30EFDB0 and Pause @ 0x30EFB22) - 17B branch-free, RIP-free
static constexpr uint64_t kRvaTimelineStopThread = 0x30EFD00ULL;
static constexpr uint8_t  kPrologueTimelineStopThread[17] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x30, 0x48, 0x8B, 0xD9, 0x48, 0x83, 0xC1, 0x30
};

static constexpr uint64_t kRvaTimerStartImpl = 0x1A45620ULL;
static constexpr uint8_t  kPrologueTimerStartImpl[19] = {
    0x40, 0x55, 0x53, 0x56, 0x57, 0x41, 0x56, 0x48, 0x8D, 0x6C, 0x24, 0xC9, 0x48, 0x81, 0xEC, 0xE0, 0x00, 0x00, 0x00
};

static constexpr uint64_t kRvaTimerStop = 0x1A44F40ULL;
static constexpr uint8_t  kPrologueTimerStop[14] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0x41, 0x08
};

// v3.7.2 Engine 4: UXD2DBitmapCache (CSP 5.2.1.0 verified @ 0x4784AE0 / 0x4783DE0 + MakeSharedDispose vtable slot 0x51011F0)
static constexpr uint64_t kRvaUXSurfaceDraw = 0x4784AE0ULL;
static constexpr uint8_t  kPrologueUXSurfaceDraw[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x18, 0x55, 0x56, 0x57, 0x41, 0x56, 0x41, 0x57, 0x48, 0x83, 0xEC, 0x70
};

static constexpr uint64_t kRvaUXSurfaceDtor = 0x4783DE0ULL;
static constexpr uint8_t  kPrologueUXSurfaceDtor[15] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x6C, 0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18
};

static constexpr uint64_t kRvaSqliteOpenV2 = 0x352B440ULL;
static constexpr uint8_t  kPrologueSqliteOpenV2[14] = {
    0x48, 0x89, 0x54, 0x24, 0x10, 0x48, 0x89, 0x4C, 0x24, 0x08, 0x55, 0x56, 0x41, 0x54
};

// v2.2 / v3.7.1 Measured-Hotspot Hooks (CSP 5.2.1.0 verified branch-free & RIP-free!)
static constexpr uint64_t kRvaDynCastNotifyLoop = 0x114A540ULL;
static constexpr uint8_t  kPrologueDynCastNotifyLoop[15] = {
    0x89, 0x54, 0x24, 0x10,                   // mov [rsp+10h], edx
    0x48, 0x89, 0x4C, 0x24, 0x08,             // mov [rsp+08h], rcx
    0x53, 0x55, 0x56, 0x57, 0x41, 0x54        // push rbx, rbp, rsi, rdi, r12
};

static constexpr uint64_t kRvaViewportBilinear4Px = 0x34B63F0ULL;
static constexpr uint8_t  kPrologueViewportBilinear4Px[14] = {
    0x48, 0x89, 0x5C, 0x24, 0x18, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56
};

// Right after `test rcx,rcx; je ret` at 0x141B69C50 (RSP untouched, exact x64 ABI, RCX guaranteed non-null!)
static constexpr uint64_t kRvaGDITextRenderInner = 0x1B89071ULL;
static constexpr uint8_t  kPrologueGDITextRenderInner[18] = {
    0x53, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x81, 0xEC, 0xC0, 0x02, 0x00, 0x00
};

// Right after `test rcx,rcx; je ret` at 0x141B50620 (RSP untouched, exact x64 ABI, RCX guaranteed non-null!)
static constexpr uint64_t kRvaShowWindowInner = 0x1B71045ULL;
static constexpr uint8_t  kPrologueShowWindowInner[15] = {
    0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0xD9, 0x48, 0x8B, 0x89, 0xD0, 0x00, 0x00, 0x00
};

static constexpr uint64_t kRvaWindowFromPoint = 0x1B65CB0ULL;
static constexpr uint8_t  kPrologueWindowFromPoint[15] = {
    0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x8B, 0x01, 0x89, 0x44, 0x24, 0x30, 0x8B, 0x41, 0x04
};

// v2.3 New Measured-Hotspot Hooks (exact verified bytes from CLIPStudioPaint.exe)
// Engine 11b: GDI Text Measure (0x141B6A1F0) - 20B with RIP-relative __security_cookie load at offset 13
static constexpr uint64_t kRvaGDITextMeasure = 0x1B896A0ULL;
static constexpr uint8_t  kPrologueGDITextMeasure[20] = {
    0x41, 0x54, 0x41, 0x56, 0x41, 0x57, 0x48, 0x81, 0xEC, 0xE0, 0x00, 0x00, 0x00, 0x48, 0x8B, 0x05, 0x4C, 0x00, 0x00, 0x04
};

// Engine 13: IsDescendantLayer (0x1422A1100) - 15B branch-free, RIP-free
static constexpr uint64_t kRvaIsDescendantLayer = 0x233AB90ULL;
static constexpr uint8_t  kPrologueIsDescendantLayer[15] = {
    0x48, 0x89, 0x5C, 0x24, 0x18, 0x48, 0x89, 0x6C, 0x24, 0x20, 0x48, 0x89, 0x54, 0x24, 0x10
};

// Engine 14: ParallelFor (0x1432E4170) - 15B branch-free, RIP-free
static constexpr uint64_t kRvaParallelFor = 0x3375620ULL;
static constexpr uint8_t  kPrologueParallelFor[15] = {
    0x48, 0x89, 0x5C, 0x24, 0x10, 0x57, 0x48, 0x83, 0xEC, 0x50, 0x48, 0x8B, 0xDA, 0x8B, 0xF9
};

// v2.4 / v3.7.1 Engine 15: CompositeLayerStackIntoOffscreen (0x1425AC550 on 5.2.1.0) - 15B branch-free, RIP-free
static constexpr uint64_t kRvaCompositeStack = 0x25AC550ULL;
static constexpr uint8_t  kPrologueCompositeStack[15] = {
    0x48, 0x8B, 0xC4,                         // mov rax, rsp
    0x55, 0x53, 0x56, 0x57,                   // push rbp, rbx, rsi, rdi
    0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57 // push r12..r15
};

// v2.5 Engine 10b: Bilinear4_Helper (0x14343CB20) - 25B branch-free, RIP-free
static constexpr uint64_t kRvaBilinear4Helper = 0x34D0150ULL;
static constexpr uint8_t  kPrologueBilinear4Helper[15] = {
    0x48, 0x8B, 0xC4, 0x48, 0x89, 0x58, 0x08, 0x48, 0x89, 0x68, 0x10, 0x48, 0x89, 0x70, 0x18
};

// v3.5.7 Engine 47: ViewportAreaBox4Px (0x143425180) - 16B branch-free, RIP-free
static constexpr uint64_t kRvaViewportAreaBox4Px = 0x34B6F20ULL;
static constexpr uint8_t  kPrologueViewportAreaBox4Px[14] = {
    0x48, 0x89, 0x5C, 0x24, 0x18, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56
};

// v2.5 Engine 16: DrawLineAlphaZero (0x1433CE760) - 16B branch-free, RIP-free
static constexpr uint64_t kRvaDrawLineAlphaZero = 0x345F420ULL;
static constexpr uint8_t  kPrologueDrawLineAlphaZero[16] = {
    0x40, 0x53, 0x56, 0x57, 0x41, 0x57, 0x48, 0x83, 0xEC, 0x38, 0x41, 0x8B, 0xF1, 0x41, 0x8B, 0xF8
};

// v2.5 Engine 17: ScreenBlitOffscreenToHDC (0x141B443A0) - 21B branch-free, RIP-free
static constexpr uint64_t kRvaScreenBlit = 0x1B64F70ULL;
static constexpr uint8_t  kPrologueScreenBlit[21] = {
    0x40, 0x55, 0x53, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x8D, 0xAC, 0x24, 0x48, 0xFE, 0xFB, 0xFF
};
// (GDI32/USER32/KERNEL32 IAT slots are resolved dynamically from PE Import Directory at runtime!)

// v2.5 Engine 18: SQLite winAccess (0x143469970) - 19B with RIP-rel __security_cookie at offset 12
static constexpr uint64_t kRvaSqliteWinAccess = 0x35040D0ULL;
static constexpr uint8_t  kPrologueSqliteWinAccess[19] = {
    0x40, 0x55, 0x41, 0x54, 0x41, 0x56, 0x41, 0x57, 0x48, 0x83, 0xEC, 0x78, 0x48, 0x8B, 0x05, 0x1D, 0x56, 0x68, 0x02
};

// v2.6 Engine 19: PWWindow::InvalidateRect inner (0x141B4EBB5, right after `test rcx,rcx; je ret`)
// 19B with RIP-rel __security_cookie at offset 4
static constexpr uint64_t kRvaInvalidateRectInner = 0x1B6F5A5ULL;
static constexpr uint8_t  kPrologueInvalidateRectInner[14] = {
    0x48, 0x83, 0xEC, 0x48, 0x48, 0x8B, 0x05, 0x50, 0xA1, 0x01, 0x04, 0x48, 0x33, 0xC4
};

// v2.6 Engine 20: PWWindow::TooltipAdd (0x141B42650) - 21B branch-free, RIP-free
static constexpr uint64_t kRvaTooltipAdd = 0x1B63280ULL;
static constexpr uint8_t  kPrologueTooltipAdd[14] = {
    0x48, 0x89, 0x5C, 0x24, 0x18, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56
};

// v2.7 / v3.7.1 Engine 21a: GetSlateDeviceUseScaling (CSP 5.2.1.0 @ 0x0A4C930) - 15B branch-free, RIP-free
static constexpr uint64_t kRvaGetSlateScaling = 0x0A4C930ULL;
static constexpr uint8_t  kPrologueGetSlateScaling[15] = {
    0x48, 0x89, 0x5C, 0x24, 0x18,             // mov [rsp+18h], rbx
    0x48, 0x89, 0x74, 0x24, 0x20,             // mov [rsp+20h], rsi
    0x57,                                     // push rdi
    0x48, 0x83, 0xEC, 0x40                    // sub rsp, 40h
};

// v2.7 Engine 21b: SQLiteConn::EnsureTableColumnsCached (0x143418CD0) - 21B branch-free, RIP-free
static constexpr uint64_t kRvaEnsureTableCols = 0x34AA8F0ULL;
static constexpr uint8_t  kPrologueEnsureTableCols[15] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x54, 0x24, 0x10, 0x55, 0x56, 0x57, 0x41, 0x54
};

// v2.7 / v3.7.1 PrefDB Write/Drop invalidators (CSP 5.2.1.0 @ 0x1BE6920 & 0x1BE6ED0)
static constexpr uint64_t kRvaPrefDbDropWrite1 = 0x1BE6920ULL;
static constexpr uint8_t  kProloguePrefDbDropWrite1[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x18,             // mov [rsp+18h], rbx
    0x55, 0x56, 0x57,                         // push rbp, rsi, rdi
    0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57 // push r12..r15
};

static constexpr uint64_t kRvaPrefDbWrite2 = 0x1BE6ED0ULL;
static constexpr uint8_t  kProloguePrefDbWrite2[19] = {
    0x48, 0x89, 0x5C, 0x24, 0x20,             // mov [rsp+20h], rbx
    0x55, 0x56, 0x57,                         // push rbp, rsi, rdi
    0x41, 0x56, 0x41, 0x57,                   // push r14, r15
    0x48, 0x81, 0xEC, 0x10, 0x01, 0x00, 0x00  // sub rsp, 110h
};

// v2.7 Engine 22: Lock-free boost::call_once Symbol ID fast paths (0x1419E58F0/870/8B0)
static constexpr uint64_t kRvaSymIdGet = 0x1A097A0ULL;
static constexpr uint8_t  kPrologueSymIdGet[14] = {
    0x40, 0x53, 0x48, 0x83, 0xEC, 0x30, 0x48, 0x8B, 0xD9, 0x48, 0x89, 0x4C, 0x24, 0x28
};

static constexpr uint64_t kRvaSymIdEq = 0x1A09720ULL;
static constexpr uint8_t  kPrologueSymIdEq[17] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x30, 0x8B, 0xFA, 0x48, 0x89, 0x4C, 0x24, 0x28
};

static constexpr uint64_t kRvaSymIdNeq = 0x1A09760ULL;
static constexpr uint8_t  kPrologueSymIdNeq[17] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x30, 0x8B, 0xFA, 0x48, 0x89, 0x4C, 0x24, 0x28
};

// v2.7 / v3.7.1 Engine 23: Zero-atomic FindLayerItem (CSP 5.2.1.0 @ 0x37B5840) - 15B branch-free, RIP-free
static constexpr uint64_t kRvaFindLayerItem = 0x37B5840ULL;
static constexpr uint8_t  kPrologueFindLayerItem[15] = {
    0x48, 0x89, 0x5C, 0x24, 0x08,             // mov [rsp+8], rbx
    0x4C, 0x89, 0x44, 0x24, 0x18,             // mov [rsp+18h], r8
    0x48, 0x89, 0x54, 0x24, 0x10              // mov [rsp+10h], rdx
};

// v3.0 / v3.7.2 Engine 24: Adaptive TTAS _mm_pause() SpinLock (all 3 variants on CSP 5.2.1.0!)
static constexpr uint64_t kRvaSpinLockLock = 0x218FD80ULL;
static constexpr uint8_t  kPrologueSpinLockLock[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x08,             // mov [rsp+8], rbx
    0x57,                                     // push rdi
    0x48, 0x83, 0xEC, 0x20,                   // sub rsp, 20h
    0x48, 0x89, 0x11,                         // mov [rcx], rdx
    0x48, 0x8B, 0xFA                          // mov rdi, rdx
};
static constexpr uint64_t kRvaSpinLockUncond = 0x218FD10ULL;
static constexpr uint8_t  kPrologueSpinLockUncond[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x08,             // mov [rsp+8], rbx
    0x57,                                     // push rdi
    0x48, 0x83, 0xEC, 0x20,                   // sub rsp, 20h
    0x48, 0x8B, 0xFA,                         // mov rdi, rdx
    0x48, 0x89, 0x11                          // mov [rcx], rdx
};
static constexpr uint64_t kRvaSpinLockRetryN = 0x218FE00ULL;
static constexpr uint8_t  kPrologueSpinLockRetryN[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x08,             // mov [rsp+8], rbx
    0x48, 0x89, 0x6C, 0x24, 0x10,             // mov [rsp+10h], rbp
    0x48, 0x89, 0x74, 0x24, 0x18,             // mov [rsp+18h], rsi
    0x57                                      // push rdi
};
// v3.7.2: Zero-Syscall Active Brush Stroke Tracker (PWBrushTool::MouseDown / MouseUp on CSP 5.2.1.0)
static constexpr uint64_t kRvaBrushMouseDown = 0x3003650ULL;
static constexpr uint8_t  kPrologueBrushMouseDown[14] = {
    0x48, 0x8B, 0xC4, 0x48, 0x89, 0x58, 0x20, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55
};
static constexpr uint64_t kRvaBrushMouseUp = 0x3007DC0ULL;
static constexpr uint8_t  kPrologueBrushMouseUp[14] = {
    0x48, 0x8B, 0xC4, 0x48, 0x89, 0x58, 0x20, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55
};
// v3.8.4 Experimental (Tools): Shift-Line Per-Point Pen Pressure (CSP 5.2.1.0)
static constexpr uint64_t kRvaBrushMouseDrag = 0x3006730ULL;
static constexpr uint8_t  kPrologueBrushMouseDrag[14] = {
    0x48, 0x8B, 0xC4, 0x48, 0x89, 0x58, 0x18, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55
};
// Issue #107: PWBrushTool::UpdateStraightLinePreview (0x2FF8820, 16B RIP-free) &
// PWToolManager::UpdateCursor (0x2B1C510, 15B RIP-free) for live snapped straight-line preview.
static constexpr uint64_t kRvaBrushUpdateStraightLinePreview = 0x2FF8820ULL;
static constexpr uint8_t  kPrologueBrushUpdateStraightLinePreview[16] = {
    0x48, 0x8B, 0xC4, 0x48, 0x89, 0x58, 0x18, 0x48, 0x89, 0x78, 0x20, 0x55, 0x48, 0x8D, 0x68, 0xA1
};
static constexpr uint64_t kRvaToolMgrUpdateCursor = 0x2B1C510ULL;
static constexpr uint8_t  kPrologueToolMgrUpdateCursor[15] = {
    0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x6C, 0x24, 0x18, 0x48, 0x89, 0x74, 0x24, 0x20
};
static constexpr uint64_t kRvaBrushDrawStraightLine = 0x326A270ULL;
static constexpr uint8_t  kPrologueBrushDrawStraightLine[17] = {
    0x40, 0x55, 0x53, 0x56, 0x57, 0x41, 0x56, 0x41, 0x57, 0x48, 0x8D, 0xAC, 0x24, 0x48, 0xFF, 0xFF, 0xFF
};
static constexpr uint64_t kRvaStrokeFinishPoints = 0x2412A90ULL;
static constexpr uint8_t  kPrologueStrokeFinishPoints[19] = {
    0x48, 0x89, 0x5C, 0x24, 0x18, 0x55, 0x56, 0x57, 0x48, 0x83, 0xEC, 0x40,
    0x48, 0x8B, 0x05, 0x5D, 0x6C, 0x77, 0x03
};
static constexpr uint64_t kRvaToolCtxIsModActive = 0x2B0CCF0ULL;
static constexpr uint8_t  kPrologueToolCtxIsModActive[14] = {
    0x48, 0x8B, 0x81, 0x30, 0x01, 0x00, 0x00, 0x4C, 0x8B, 0x81, 0x38, 0x01, 0x00, 0x00
};
// v3.8.4 Experimental (Tools): Command Bar Groups (CSP 5.2.1.0)
static constexpr uint64_t kRvaToolBarPlaceButtons = 0x1142690ULL;
static constexpr uint8_t  kPrologueToolBarPlaceButtons[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x18, 0x55, 0x56, 0x57,
    0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57
};
static constexpr uint64_t kRvaToolBarNotifyChanged = 0x1138120ULL;
static constexpr uint8_t  kPrologueToolBarNotifyChanged[15] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74,
    0x24, 0x10, 0x57, 0x48, 0x83, 0xEC, 0x50
};
static constexpr uint64_t kRvaToolBarSaveDefault = 0x11378F0ULL;
static constexpr uint8_t  kPrologueToolBarSaveDefault[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x74,
    0x24, 0x18, 0x48, 0x89, 0x7C, 0x24, 0x20, 0x55
};
// v3.8.5 Experimental (Tools): Per-Tool Brush Size Lock (CSP 5.2.1.0)
static constexpr uint64_t kRvaSetParamSLength = 0x04A8190ULL;
static constexpr uint8_t  kPrologueSetParamSLength[20] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x6C, 0x24, 0x10,
    0x48, 0x89, 0x74, 0x24, 0x18, 0x48, 0x89, 0x7C, 0x24, 0x20
};
static constexpr uint64_t kRvaSetParamSLengthOnVData = 0x04A83B0ULL;
static constexpr uint8_t  kPrologueSetParamSLengthOnVData[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x4C, 0x89, 0x4C, 0x24, 0x20,
    0x4C, 0x89, 0x44, 0x24, 0x18, 0x55
};
static constexpr uint64_t kRvaBrushSizeChangeDrag = 0x30F3CE0ULL;
static constexpr uint8_t  kPrologueBrushSizeChangeDrag[17] = {
    0x48, 0x89, 0x5C, 0x24, 0x18, 0x48, 0x89, 0x74, 0x24, 0x20,
    0x55, 0x57, 0x41, 0x56, 0x48, 0x8B, 0xEC
};
static constexpr uint64_t kRvaToolOptCtrlDoLayout = 0x2E60CA0ULL;
static constexpr uint8_t  kPrologueToolOptCtrlDoLayout[15] = {
    0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18,
    0x48, 0x89, 0x7C, 0x24, 0x20
};
// v3.8.5 Experimental (General): Side-by-Side Panel Docking (CSP 5.2.1.0)
static constexpr uint64_t kRvaBoothOnDropView    = 0x1CAC4D0ULL;
static constexpr uint8_t  kPrologueBoothOnDropView[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x18, 0x55, 0x56, 0x57,
    0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57
};
static constexpr uint64_t kRvaBoothExecuteDrop   = 0x1CA2010ULL;
static constexpr uint8_t  kPrologueBoothExecuteDrop[21] = {
    0x40, 0x55, 0x53, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57,
    0x48, 0x8D, 0xAC, 0x24, 0xF8, 0xFE, 0xFF, 0xFF
};
static constexpr uint64_t kRvaDockOnChildRemoved = 0x1C7A2E0ULL;
static constexpr uint8_t  kPrologueDockOnChildRemoved[19] = {
    0x48, 0x89, 0x54, 0x24, 0x10, 0x53, 0x55, 0x56, 0x57,
    0x41, 0x54, 0x41, 0x56, 0x41, 0x57, 0x48, 0x83, 0xEC, 0x60
};
static constexpr uint64_t kRvaBoothSetCollapseState = 0x1CA7340ULL;
static constexpr uint8_t  kPrologueBoothSetCollapseState[19] = {
    0x4C, 0x8B, 0xDC, 0x55, 0x53, 0x56, 0x41, 0x56, 0x49, 0x8D,
    0x6B, 0xA1, 0x48, 0x81, 0xEC, 0x88, 0x00, 0x00, 0x00
};

// v3.0 Engine 26: Scanline-Coherent AVX2 Nearest/Affine Viewport Resampler (0x14343AD50) - 15B branch-free, RIP-free
static constexpr uint64_t kRvaViewportNearest = 0x34CCFB0ULL;
static constexpr uint8_t  kPrologueViewportNearest[15] = {
    0x48, 0x8B, 0xC4, 0x53, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57
};

// v3.0 / v3.7.1 Engine 27: Lock-Striped Virtual Memory Tile Slab Pool (0x142193E20 & 0x142193E40 on 5.2.1.0)
static constexpr uint64_t kRvaVirtAllocWrap = 0x2193E20ULL;
static constexpr uint8_t  kPrologueVirtAllocWrap[17] = {
    0x48, 0x63, 0xD1,                         // movsxd rdx, ecx
    0x41, 0xB9, 0x04, 0x00, 0x00, 0x00,       // mov r9d, 4
    0x33, 0xC9,                               // xor ecx, ecx
    0x41, 0xB8, 0x00, 0x30, 0x10, 0x00        // mov r8d, 103000h
};

// Note: 0x142193E40 is 15B total ending in `jmp [VirtualFree]`; detour calls ::VirtualFree directly (never trampoline!)
static constexpr uint64_t kRvaVirtFreeWrap = 0x2193E40ULL;
static constexpr uint8_t  kPrologueVirtFreeWrap[15] = {
    0x33, 0xD2,                               // xor edx, edx
    0x41, 0xB8, 0x00, 0x80, 0x00, 0x00,       // mov r8d, 8000h
    0x48, 0xFF, 0x25, 0xA9, 0x68, 0x97, 0x02  // jmp qword ptr [VirtualFree]
};

// v3.1 / v3.7.1 Engine 15 v4 Write-Invalidator: TileEntry::UnlockWrite (0x1434D1780 on 5.2.1.0) - 18B (detour calls helpers directly!)
static constexpr uint64_t kRvaTileUnlockWrite = 0x34D1780ULL;
static constexpr uint8_t  kPrologueTileUnlockWrite[18] = {
    0x40, 0x53,                               // push rbx
    0x48, 0x83, 0xEC, 0x20,                   // sub rsp, 20h
    0x48, 0x8B, 0xD9,                         // mov rbx, rcx
    0x48, 0x83, 0xC1, 0x38,                   // add rcx, 38h
    0xE8, 0x5E, 0x06, 0xFD, 0xFF              // call 0x1434A1DF0
};

// v3.1 Feature 1: Native "Turbo" Preferences Section (0xDC74C0 / 0xDC81D0 / 0xDCA5E0) - 16B branch-free, RIP-free
static constexpr uint64_t kRvaPrefDoModal = 0x0ULL;
static constexpr uint8_t  kProloguePrefDoModal[16] = {
    0x48, 0x89, 0x54, 0x24, 0x10, 0x48, 0x89, 0x4C, 0x24, 0x08, 0x55, 0x53, 0x56, 0x57, 0x41, 0x54
};

static constexpr uint64_t kRvaPrefLayoutInit = 0x0ULL;
static constexpr uint8_t  kProloguePrefLayoutInit[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x18, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57
};

static constexpr uint64_t kRvaPrefUpdatePage = 0x0ULL;
static constexpr uint8_t  kProloguePrefUpdatePage[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18, 0x48, 0x89, 0x7C, 0x24, 0x20, 0x55
};

// v3.7.1 Feature 11: Native UI-Synced Layer Selection (PWCanvasModel::SetCurrentLayer @ 0x2AB7E30) - 15B RIP-free
static constexpr uint64_t kRvaCanvasModelSetCur = 0x2AB7E30ULL;
static constexpr uint8_t  kPrologueCanvasModelSetCur[15] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x18, 0x48, 0x89, 0x54, 0x24, 0x10
};

// v3.7.1 Feature 11: Native Shortcut Settings Auto-Actions Menu + Command Dispatch (0x2BE2E50 / 0x1A5F870)
static constexpr uint64_t kRvaGetAutoActionMenu = 0x2BE2E50ULL;
static constexpr uint8_t  kPrologueGetAutoActionMenu[15] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x18, 0x48, 0x89, 0x7C, 0x24, 0x20
};

static constexpr uint64_t kRvaCmdInner = 0x1A5F870ULL;
static constexpr uint8_t  kPrologueCmdInner[14] = {
    0x40, 0x55, 0x53, 0x56, 0x57, 0x41, 0x56, 0x41, 0x57, 0x48, 0x8D, 0x6C, 0x24, 0x88
};

static constexpr uint64_t kRvaLayerMgrSetCur = 0x2349C30ULL;
static constexpr uint8_t  kPrologueLayerMgrSetCur[15] = {
    0x48, 0x89, 0x5C, 0x24, 0x18, 0x48, 0x89, 0x74, 0x24, 0x20, 0x48, 0x89, 0x54, 0x24, 0x10
};

static constexpr uint64_t kRvaSelectSubTool = 0x2B210C0ULL;
static constexpr uint8_t  kPrologueSelectSubTool[15] = {
    0x48, 0x89, 0x5C, 0x24, 0x18, 0x48, 0x89, 0x54, 0x24, 0x10, 0x55, 0x56, 0x57, 0x41, 0x56
};

// v3.7.24: PWToolManager::NotifyVariantPropChanged (0x2B20240) - 17B branch-free, RIP-free (captures all Tool Settings edits while recording!)
static constexpr uint64_t kRvaNotifyVariantPropChanged = 0x2B20240ULL;
static constexpr uint8_t  kPrologueNotifyVariantPropChanged[17] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x4C, 0x89, 0x44, 0x24, 0x18, 0x55, 0x56, 0x57, 0x48, 0x83, 0xEC, 0x60
};

// v3.2 Engine 28: Fast Zero-Alloc RFC 1951 Inflate (PWZLib::InflateCore @ 0x3416270) - 19B branch-free, RIP-free
static constexpr uint64_t kRvaPWZLibInflateCore = 0x34A7ED0ULL;
static constexpr uint8_t  kProloguePWZLibInflateCore[15] = {
    0x4C, 0x8B, 0xDC, 0x49, 0x89, 0x5B, 0x08, 0x49, 0x89, 0x73, 0x18, 0x45, 0x89, 0x4B, 0x20
};

// v3.2 Engine 29: AVX2 SIMD Adler-32 (PWZLib::Adler32 @ 0x3415DB0) - 15B branch-free, RIP-free
static constexpr uint64_t kRvaPWZLibAdler32 = 0x34A7A20ULL;
static constexpr uint8_t  kProloguePWZLibAdler32[15] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x8B, 0xFA, 0x48, 0x8B, 0xD9
};

// v3.2 Engine 30: Sequential-Scan File I/O Booster (PWFile::CreateFileW_Wrapper @ 0x20FDD20 + CreateFileW IAT @ 0x43EC7C8)
static constexpr uint64_t kRvaPWFileCreateWrap = 0x21947D0ULL;
static constexpr uint8_t  kProloguePWFileCreateWrap[15] = {
    0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18, 0x48, 0x89, 0x4C, 0x24, 0x08
};

// v3.2 Engine 31a: Startup Empty-List Font Enumeration Skip (AddFontResourceExW_Loop @ 0x1B6B460) - 18B branch-free, RIP-free
static constexpr uint64_t kRvaAddFontResLoop = 0x1B8AAA0ULL;
static constexpr uint8_t  kPrologueAddFontResLoop[18] = {
    0x40, 0x55, 0x53, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x8D, 0x6C, 0x24, 0xE1
};

// v3.3 Feature 4: Running File History Hooks (CSP 5.2.1.0 verified!)
static constexpr uint64_t kRvaDbChunkOpen = 0x4263D90ULL;
static constexpr uint8_t  kPrologueDbChunkOpen[15] = {
    0x40, 0x55, 0x53, 0x56, 0x57, 0x41, 0x56, 0x48, 0x8D, 0xAC, 0x24, 0x10, 0xFF, 0xFF, 0xFF
};
static constexpr uint64_t kRvaDbChunkClose = 0x4263940ULL;
static constexpr uint8_t  kPrologueDbChunkClose[14] = {
    0x48, 0x89, 0x5C, 0x24, 0x18, 0x48, 0x89, 0x4C, 0x24, 0x08, 0x56, 0x57, 0x41, 0x54
};
static constexpr uint64_t kRvaUndoNotifySingle = 0x1BEDA50ULL;
static constexpr uint8_t  kPrologueUndoNotifySingle[15] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x6C, 0x24, 0x10, 0x4C, 0x89, 0x4C, 0x24, 0x20
};
static constexpr uint64_t kRvaUndoNotifyBatch = 0x1BEDC40ULL;
static constexpr uint8_t  kPrologueUndoNotifyBatch[14] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x6C, 0x24, 0x10, 0x56, 0x57, 0x41, 0x56
};
static constexpr uint64_t kRvaAutoRecOnTimer = 0x620F40ULL;
static constexpr uint8_t  kPrologueAutoRecOnTimer[15] = {
    0x48, 0x8B, 0xC4, 0x48, 0x89, 0x58, 0x08, 0x48, 0x89, 0x68, 0x10, 0x48, 0x89, 0x70, 0x20
};

// v3.3.5 / v3.7.2 Engine 33: 3D OpenGL Readback RGBA->BGRA+Alpha Un-Premultiply (CSP 5.2.1.0 @ 0x26C3290) - 15B branch-free, RIP-free
static constexpr uint64_t kRvaCopy3DReadback = 0x26C3290ULL;
static constexpr uint8_t  kPrologueCopy3DReadback[15] = {
    0x48, 0x89, 0x5C, 0x24, 0x08,             // mov [rsp+8], rbx
    0x48, 0x89, 0x6C, 0x24, 0x18,             // mov [rsp+18h], rbp
    0x48, 0x89, 0x74, 0x24, 0x20              // mov [rsp+20h], rsi
};

// v3.3.8 Engine 34a: In-RAM ExternalChunk Index Cache (CSP 5.2.1.0 verified: 0x42672F0 / 0x426AB70 / 0x3542E20)
static constexpr uint64_t kRvaReadChunkSlot = 0x42672F0ULL;
static constexpr uint8_t  kPrologueReadChunkSlot[19] = {
    0x40, 0x53, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57,
    0x48, 0x81, 0xEC, 0xE0, 0x03, 0x00, 0x00  // push rbx..r15; sub rsp, 3E0h
};
// Verified 5.2.1.0 PWDBSQLiteChunk::ExecChunkSqlRw(sqlite3*, PWString*) @ 0x14426A110 (19 callers, clean 18B prologue).
static constexpr uint64_t kRvaExecChunkSqlRw = 0x426A110ULL;
static constexpr uint8_t  kPrologueExecChunkSqlRw[18] = {
    0x48, 0x89, 0x5C, 0x24, 0x18,             // mov [rsp+18h], rbx
    0x48, 0x89, 0x74, 0x24, 0x20,             // mov [rsp+20h], rsi
    0x57,                                     // push rdi
    0x48, 0x81, 0xEC, 0x80, 0x00, 0x00, 0x00  // sub rsp, 80h
};
static constexpr uint64_t kRvaSqliteCloseImpl = 0x3542E20ULL;
static constexpr uint8_t  kPrologueSqliteCloseImpl[14] = {
    0x48, 0x89, 0x7C, 0x24, 0x20, 0x41, 0x56, 0x48, 0x83, 0xEC, 0x30, 0x44, 0x8B, 0xF2
};

// v3.3.8 Engine 35a/b/c: Copy/Paste, Undo & Playback AVX2 + Lock-Free Accelerators
static constexpr uint64_t kRvaAncestorFlag16C = 0x233BD60ULL;
static constexpr uint8_t  kPrologueAncestorFlag16C[17] = {
    0x48, 0x89, 0x6C, 0x24, 0x20, 0x56, 0x48, 0x83, 0xEC, 0x20, 0xF6, 0x81, 0x6C, 0x01, 0x00, 0x00, 0x01
};
static constexpr uint64_t kRvaOffscreenBounds = 0x3452DA0ULL;
static constexpr uint8_t  kPrologueOffscreenBounds[15] = {
    0x4C, 0x89, 0x44, 0x24, 0x18,             // mov [rsp+18h], r8
    0x48, 0x89, 0x54, 0x24, 0x10,             // mov [rsp+10h], rdx
    0x53, 0x56, 0x57, 0x41, 0x54              // push rbx, rsi, rdi, r12
};
static constexpr uint64_t kRvaUniformTileCheck = 0x3468820ULL;
static constexpr uint8_t  kPrologueUniformTileCheck[15] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x6C, 0x24, 0x18, 0x48, 0x89, 0x74, 0x24, 0x20
};

// v3.4.0 Engine 34b / 35d / 15v7 + v3.4.2 Engine 34c / 37
static constexpr uint64_t kRvaAreaBoxResample = 0x3475F80ULL;
static constexpr uint8_t  kPrologueAreaBoxResample[15] = {
    0x48, 0x8B, 0xC4, 0x55, 0x53, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57
};
static constexpr uint64_t kRvaBilinearResample = 0x3473E50ULL;
static constexpr uint8_t  kPrologueBilinearResample[14] = {
    0x48, 0x89, 0x5C, 0x24, 0x20, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56
};
static constexpr uint64_t kRvaBicubicResample = 0x3472C60ULL;
static constexpr uint8_t  kPrologueBicubicResample[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x20, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57
};
static constexpr uint64_t kRvaResampleRect = 0x3474E60ULL;
static constexpr uint8_t  kPrologueResampleRect[15] = {
    0x48, 0x8B, 0xC4, 0x55, 0x53, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57
};
static constexpr uint64_t kRvaSqlSchemaPairFind = 0x34A9F80ULL;
static constexpr uint8_t  kPrologueSqlSchemaPairFind[15] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x6C, 0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18
};
static constexpr uint64_t kRvaUIWidgetTreeVisible = 0x19F3EE0ULL;
static constexpr uint8_t  kPrologueUIWidgetTreeVisible[14] = {
    0x48, 0x83, 0xEC, 0x48, 0x83, 0xB9, 0xCC, 0x00, 0x00, 0x00, 0x00, 0x48, 0x8B, 0xD1
};
static constexpr uint64_t kRvaTimelineEmitFrame = 0x30EF7B0ULL;
static constexpr uint8_t  kPrologueTimelineEmitFrame[15] = {
    0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x6C, 0x24, 0x18, 0x48, 0x89, 0x74, 0x24, 0x20
};
static constexpr uint64_t kRvaTimelineSetFrame = 0x2062BB0ULL;
static constexpr uint8_t  kPrologueTimelineSetFrame[16] = {
    0xF2, 0x0F, 0x11, 0x49, 0x20,             // movsd [rcx+20h], xmm1
    0xC3,                                     // ret
    0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC
};
static constexpr uint64_t kRvaTimelineGetFrame = 0x2062AF0ULL;
static constexpr uint8_t  kPrologueTimelineGetFrame[16] = {
    0xF2, 0x0F, 0x10, 0x41, 0x20,             // movsd xmm0, [rcx+20h]
    0xC3,                                     // ret
    0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC
};
static constexpr uint64_t kRvaUpdateToolPropView = 0x11CA490ULL;
static constexpr uint8_t  kPrologueUpdateToolPropView[15] = {
    0x48, 0x89, 0x5C, 0x24, 0x18,             // mov [rsp+18h], rbx
    0x48, 0x89, 0x74, 0x24, 0x20,             // mov [rsp+20h], rsi
    0x48, 0x89, 0x4C, 0x24, 0x08              // mov [rsp+08h], rcx
};
static constexpr uint64_t kRvaRebuildToolOptCtrls = 0x11AC6E0ULL;
static constexpr uint8_t  kPrologueRebuildToolOptCtrls[15] = {
    0x48, 0x89, 0x5C, 0x24, 0x10,             // mov [rsp+10h], rbx
    0x48, 0x89, 0x6C, 0x24, 0x18,             // mov [rsp+18h], rbp
    0x48, 0x89, 0x74, 0x24, 0x20              // mov [rsp+20h], rsi
};
static constexpr uint64_t kRvaApplyWorkspace = 0x33D440ULL;
static constexpr uint8_t  kPrologueApplyWorkspace[19] = {
    0x40, 0x53,                               // push rbx
    0x56,                                     // push rsi
    0x57,                                     // push rdi
    0x41, 0x54,                               // push r12
    0x41, 0x55,                               // push r13
    0x41, 0x56,                               // push r14
    0x41, 0x57,                               // push r15
    0x48, 0x81, 0xEC, 0x10, 0x03, 0x00, 0x00  // sub rsp, 310h (CSP 5.2.1.0 verified @ 0x33D440)
};
// Issue #115: URApp::SaveDockPlacementBlob(ur_app, out_pwdata) — only 2 callers (Placement\dock & .spws)
static constexpr uint64_t kRvaSaveDockPlacementBlob = 0x3DFC30ULL;
static constexpr uint8_t  kPrologueSaveDockPlacementBlob[20] = {
    0x48, 0x89, 0x5C, 0x24, 0x18,             // mov [rsp+18h], rbx
    0x56,                                     // push rsi
    0x57,                                     // push rdi
    0x41, 0x54,                               // push r12
    0x41, 0x56,                               // push r14
    0x41, 0x57,                               // push r15
    0x48, 0x81, 0xEC, 0xB0, 0x03, 0x00, 0x00  // sub rsp, 3B0h (CSP 5.2.1.0 verified @ 0x3DFC30)
};
// v3.4.3 / v3.7.2 Engine 38 + 51: 3D Macro-Tile GPU FBO Batching + 3D Tile Cache (CSP 5.2.1.0 @ 0x2425F00 / 0x2425640 / 0x347E410)
static constexpr uint64_t kRvaRender3DToOffscreen = 0x2425F00ULL;
static constexpr uint8_t  kPrologueRender3DToOffscreen[15] = {
    0x48, 0x8B, 0xC4,                         // mov rax, rsp
    0x55, 0x53, 0x56, 0x57,                   // push rbp, rbx, rsi, rdi
    0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57 // push r12..r15
};
static constexpr uint64_t kRvaRender3DPreview = 0x2425640ULL;
static constexpr uint8_t  kPrologueRender3DPreview[21] = {
    0x40, 0x55, 0x53, 0x56, 0x57,             // push rbp, rbx, rsi, rdi
    0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57, // push r12..r15
    0x48, 0x8D, 0xAC, 0x24, 0x98, 0xFB, 0xFF, 0xFF  // lea rbp, [rsp-468h] (CSP 5.2.1.0 verified)
};
static constexpr uint64_t kRvaTileIteratorInit = 0x347E410ULL;
static constexpr uint8_t  kPrologueTileIteratorInit[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x20, 0x55, 0x56, 0x57, 0x41, 0x56, 0x41, 0x57, 0x48, 0x83, 0xEC, 0x50
};
// v3.5.0 / v3.7.1 Feature 6: Smooth Viewport Zoom & Rotate (CSP 5.2.1.0 @ 0x2AEC5A0 / 0x2AEA6A0 / 0x2ADE4E0)
static constexpr uint64_t kRvaCanvasSetZoomCore = 0x2AEC5A0ULL;
static constexpr uint8_t  kPrologueCanvasSetZoomCore[15] = {
    0x48, 0x8B, 0xC4,                         // mov rax, rsp
    0x48, 0x89, 0x58, 0x10,                   // mov [rax+10h], rbx
    0x48, 0x89, 0x70, 0x20,                   // mov [rax+20h], rsi
    0x55, 0x57, 0x41, 0x56                    // push rbp, rdi, r14
};
static constexpr uint64_t kRvaCanvasSetRotationCore = 0x2AEA6A0ULL;
static constexpr uint8_t  kPrologueCanvasSetRotationCore[15] = {
    0x48, 0x89, 0x5C, 0x24, 0x10,             // mov [rsp+10h], rbx
    0x48, 0x89, 0x4C, 0x24, 0x08,             // mov [rsp+08h], rcx
    0x57,                                     // push rdi
    0x48, 0x83, 0xEC, 0x50                    // sub rsp, 50h
};
// v3.5.37 / v3.7.1: Capture active CanvasView weak_ptr on any scale query so Refresh Canvas works even before first zoom/rotate
static constexpr uint64_t kRvaCanvasGetScale = 0x2ADE4E0ULL;
static constexpr uint8_t  kPrologueCanvasGetScale[16] = {
    0x48, 0x8B, 0xC4,                         // mov rax, rsp
    0x48, 0x89, 0x58, 0x10,                   // mov [rax+10h], rbx
    0x48, 0x89, 0x78, 0x18,                   // mov [rax+18h], rdi
    0x55,                                     // push rbp
    0x48, 0x8D, 0x68, 0xA1                    // lea rbp, [rax-5Fh]
};
// v3.5.3 / v3.7.1 Feature 7: Rotate From Center of Mouse Drag Start (CSP 5.2.1.0 @ 0x31582C0 [RIP@11] / 0x3158410)
static constexpr uint64_t kRvaRotateToolMouseDown = 0x31582C0ULL;
static constexpr uint8_t  kPrologueRotateToolMouseDown[18] = {
    0x40, 0x53, 0x56, 0x57,                   // push rbx, rsi, rdi
    0x48, 0x81, 0xEC, 0xB0, 0x00, 0x00, 0x00, // sub rsp, 0B0h
    0x48, 0x8B, 0x05, 0x2E, 0x14, 0xA3, 0x02  // mov rax, [rip+__security_cookie] @ offset 11
};
static constexpr uint64_t kRvaRotateToolMouseDrag = 0x3158410ULL;
static constexpr uint8_t  kPrologueRotateToolMouseDrag[15] = {
    0x48, 0x8B, 0xC4,                         // mov rax, rsp
    0x48, 0x89, 0x58, 0x18,                   // mov [rax+18h], rbx
    0x48, 0x89, 0x70, 0x20,                   // mov [rax+20h], rsi
    0x55, 0x57, 0x41, 0x56                    // push rbp, rdi, r14
};
// v3.5.1 / v3.7.1 Engines 39-42: Multi-Core Canvas Zoom/Pan & Fast Overlay Line Engines
static constexpr uint64_t kRvaPWOffClearRect = 0x345EF40ULL;
static constexpr uint8_t  kProloguePWOffClearRect[14] = {
    0x48, 0x89, 0x5C, 0x24, 0x18, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56
};
static constexpr uint64_t kRvaDrawOverlayPixel = 0x1B0CD70ULL;
static constexpr uint8_t  kPrologueDrawOverlayPixel[15] = {
    0x48, 0x89, 0x5C, 0x24, 0x08,             // mov [rsp+08h], rbx
    0x48, 0x89, 0x6C, 0x24, 0x10,             // mov [rsp+10h], rbp
    0x48, 0x89, 0x74, 0x24, 0x18              // mov [rsp+18h], rsi
};
static constexpr uint64_t kRvaPWOffCompositeRect = 0x345FAE0ULL;
static constexpr uint8_t  kProloguePWOffCompositeRect[15] = {
    0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18, 0x48, 0x89, 0x7C, 0x24, 0x20
};
static constexpr uint64_t kRvaPWOffFillRect = 0x3466C10ULL;
static constexpr uint8_t  kProloguePWOffFillRect[19] = {
    0x40, 0x55, 0x53, 0x56, 0x57, 0x41, 0x54, 0x41, 0x56, 0x41, 0x57, 0x48, 0x8D, 0xAC, 0x24, 0x20, 0xFF, 0xFF, 0xFF
};
// v3.5.2 / v3.7.1 Engines 43-45: PropBag::GetInt32 (0x140623700) + PWOffscreen::CopyRectSimple + DrawOverlayLine
static constexpr uint64_t kRvaPropBagGetInt32 = 0x0623700ULL;
static constexpr uint8_t  kProloguePropBagGetInt32[15] = {
    0x48, 0x89, 0x5C, 0x24, 0x08,             // mov [rsp+8], rbx
    0x48, 0x89, 0x74, 0x24, 0x10,             // mov [rsp+10h], rsi
    0x57,                                     // push rdi
    0x48, 0x83, 0xEC, 0x40                    // sub rsp, 40h
};
static constexpr uint64_t kRvaPWOffCopyRectSimple = 0x34614C0ULL;
static constexpr uint8_t  kProloguePWOffCopyRectSimple[15] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10, 0x48, 0x89, 0x7C, 0x24, 0x18
};
static constexpr uint64_t kRvaDrawOverlayLine = 0x1B0A950ULL;
static constexpr uint8_t  kPrologueDrawOverlayLine[20] = {
    0x40, 0x53, 0x57, 0x41, 0x54,             // push rbx, rdi, r12
    0x48, 0x81, 0xEC, 0xF0, 0x00, 0x00, 0x00, // sub rsp, 0F0h
    0x48, 0x83, 0xB9, 0x28, 0x01, 0x00, 0x00, 0x00 // cmp qword ptr [rcx+128h], 0
};
// v3.5.4 / v3.7.1 Engine 46: Register-Cached Inline Overlay DrawIntLine (CSP 5.2.1.0 @ 0x1B0A1D0)
static constexpr uint64_t kRvaDrawOverlayIntLine = 0x1B0A1D0ULL;
static constexpr uint8_t  kPrologueDrawOverlayIntLine[14] = {
    0x48, 0x8B, 0xC4,                         // mov rax, rsp
    0x4C, 0x89, 0x48, 0x20,                   // mov [rax+20h], r9
    0x4C, 0x89, 0x40, 0x18,                   // mov [rax+18h], r8
    0x53, 0x56, 0x57                          // push rbx, rsi, rdi
};
// v3.5.8 Engine 48: Bit-Exact AVX2 FillTileSubRect (0x14341B6E0) & FillTileFull (0x14341BFB0)
static constexpr uint64_t kRvaFillTileSubRect = 0x34AD070ULL;
static constexpr uint8_t  kPrologueFillTileSubRect[15] = {
    0x4C, 0x8B, 0xDC, 0x4D, 0x89, 0x4B, 0x20, 0x53, 0x56, 0x41, 0x57, 0x48, 0x83, 0xEC, 0x70
};
static constexpr uint64_t kRvaFillTileFull = 0x34AD9B0ULL;
static constexpr uint8_t  kPrologueFillTileFull[17] = {
    0x48, 0x8B, 0xC4, 0x57, 0x41, 0x54, 0x41, 0x56, 0x48, 0x83, 0xEC, 0x70, 0x48, 0x83, 0x79, 0x18, 0x00
};
// v3.5.9 / v3.7.2 Engine 38v2: Bulletproof C3DReadbackMgr::Begin (CSP 5.2.1.0 @ 0x26C41F0) auto-grow guard
static constexpr uint64_t kRvaReadbackMgrBegin = 0x26C41F0ULL;
static constexpr uint8_t  kPrologueReadbackMgrBegin[15] = {
    0x48, 0x89, 0x5C, 0x24, 0x08,             // mov [rsp+8], rbx
    0x48, 0x89, 0x54, 0x24, 0x10,             // mov [rsp+10h], rdx
    0x57,                                     // push rdi
    0x48, 0x83, 0xEC, 0x30                    // sub rsp, 30h
};
// v3.5.51 / v3.7.2 Engine 38v4: Dynamic GPU FBO Resize hooks (CSP 5.2.1.0 @ 0x45A8DD0 Main / 0x45AAAD0 Simple)
static constexpr uint64_t kRva3DResizeFboMain = 0x45A8DD0ULL;
static constexpr uint8_t  kPrologue3DResizeFboMain[15] = {
    0x48, 0x89, 0x5C, 0x24, 0x20,             // mov [rsp+20h], rbx
    0x4C, 0x89, 0x44, 0x24, 0x18,             // mov [rsp+18h], r8
    0x48, 0x89, 0x54, 0x24, 0x10              // mov [rsp+10h], rdx
};
static constexpr uint64_t kRva3DResizeFboSimple = 0x45AAAD0ULL;
static constexpr uint8_t  kPrologue3DResizeFboSimple[14] = {
    0x4C, 0x89, 0x44, 0x24, 0x18,             // mov [rsp+18h], r8
    0x48, 0x89, 0x54, 0x24, 0x10,             // mov [rsp+10h], rdx
    0x55, 0x53, 0x56, 0x57                    // push rbp, rbx, rsi, rdi
};
// v3.5.9 / v3.7.1 Engine 49: Non-Temporal AVX2 TileSlabBlock::LockSlot (CSP 5.2.1.0 @ 0x34EBCD0)
static constexpr uint64_t kRvaTileSlabLockSlot = 0x34EBCD0ULL;
static constexpr uint8_t  kPrologueTileSlabLockSlot[15] = {
    0x48, 0x89, 0x5C, 0x24, 0x10,             // mov [rsp+10h], rbx
    0x48, 0x89, 0x6C, 0x24, 0x18,             // mov [rsp+18h], rbp
    0x48, 0x89, 0x7C, 0x24, 0x20              // mov [rsp+20h], rdi
};
// v3.7.46 Engine 81: Coalesced Contiguous-Run SWP_0 TileSlab::SwapIn & SwapOut (CSP 5.2.1.0 @ 0x34EBEC0 / 0x34EC180)
static constexpr uint64_t kRvaTileSlabSwapIn = 0x34EBEC0ULL;
static constexpr uint8_t  kPrologueTileSlabSwapIn[15] = {
    0x48, 0x89, 0x5C, 0x24, 0x08,             // mov [rsp+08h], rbx
    0x48, 0x89, 0x6C, 0x24, 0x10,             // mov [rsp+10h], rbp
    0x48, 0x89, 0x74, 0x24, 0x18              // mov [rsp+18h], rsi
};
static constexpr uint64_t kRvaTileSlabSwapOut = 0x34EC180ULL;
static constexpr uint8_t  kPrologueTileSlabSwapOut[15] = {
    0x48, 0x89, 0x5C, 0x24, 0x08,             // mov [rsp+08h], rbx
    0x48, 0x89, 0x6C, 0x24, 0x10,             // mov [rsp+10h], rbp
    0x48, 0x89, 0x74, 0x24, 0x18              // mov [rsp+18h], rsi
};
// v3.7.46 Engine 82: Playback Pre-Cache Frame Hook (CanvasView::RenderPreCacheFrame @ 0x2AE5D80)
static constexpr uint64_t kRvaRenderPreCacheFrame = 0x2AE5D80ULL;
static constexpr uint8_t  kPrologueRenderPreCacheFrame[15] = {
    0x48, 0x89, 0x5C, 0x24, 0x10,             // mov [rsp+10h], rbx
    0x48, 0x89, 0x74, 0x24, 0x20,             // mov [rsp+20h], rsi
    0x48, 0x89, 0x4C, 0x24, 0x08              // mov [rsp+08h], rcx
};
// v3.7.47 Engine 49v2: Universal WM_PAINT partial-row slab-zero guard (PWOffscreen::LockTile @ 0x3455C90)
static constexpr uint64_t kRvaPWOffLockTile = 0x3455C90ULL;
static constexpr uint8_t  kProloguePWOffLockTile[15] = {
    0x48, 0x89, 0x5C, 0x24, 0x08,             // mov [rsp+08h], rbx
    0x48, 0x89, 0x74, 0x24, 0x18,             // mov [rsp+18h], rsi
    0x57,                                     // push rdi
    0x48, 0x83, 0xEC, 0x20                    // sub rsp, 20h
};
// v3.7.48 Engine 77: Timeline Track Effective Label Color Memoizer (PWTimeLineTrack::GetEffectiveLabelColor @ 0x3797520)
static constexpr uint64_t kRvaTlTrackEffColor = 0x3797520ULL;
static constexpr uint8_t  kPrologueTlTrackEffColor[15] = {
    0x48, 0x89, 0x5C, 0x24, 0x10,             // mov [rsp+10h], rbx
    0x48, 0x89, 0x74, 0x24, 0x18,             // mov [rsp+18h], rsi
    0x48, 0x89, 0x7C, 0x24, 0x20              // mov [rsp+20h], rdi
};
// v3.7.49 Engine 78: Zero-Atomic Self-Validating O(1) PWTimeLine::FindTrackByLayer (0x37B5430)
static constexpr uint64_t kRvaTlFindTrackByLayer = 0x37B5430ULL;
static constexpr uint8_t  kPrologueTlFindTrackByLayer[16] = {
    0x4C, 0x89, 0x44, 0x24, 0x18,             // mov [rsp+18h], r8
    0x48, 0x89, 0x54, 0x24, 0x10,             // mov [rsp+10h], rdx
    0x48, 0x89, 0x4C, 0x24, 0x08,             // mov [rsp+08h], rcx
    0x53                                      // push rbx
};
// v3.7.50 Engine 79: Timeline Layer Effective Label Color Memoizer (PWTimeLine::GetLayerEffectiveLabelColor @ 0x3028CC0)
static constexpr uint64_t kRvaTlLayerEffColor = 0x3028CC0ULL;
static constexpr uint8_t  kPrologueTlLayerEffColor[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x18,             // mov [rsp+18h], rbx
    0x48, 0x89, 0x74, 0x24, 0x20,             // mov [rsp+20h], rsi
    0x55, 0x57, 0x41, 0x54, 0x41, 0x56        // push rbp, rdi, r12, r14
};
// v3.7.51 Engine 80: Timeline Overscan Scroll Cache (PWTrackClipView::Draw @ 0x32B1F10)
static constexpr uint64_t kRvaTlTrackClipDraw = 0x32B1F10ULL;
static constexpr uint8_t  kPrologueTlTrackClipDraw[16] = {
    0x48, 0x8B, 0xC4,                         // mov rax, rsp
    0x48, 0x89, 0x58, 0x18,                   // mov [rax+18h], rbx
    0x55, 0x56, 0x57,                         // push rbp, rsi, rdi
    0x41, 0x54, 0x41, 0x55, 0x41, 0x56        // push r12, r13, r14
};
// Engine 83 PR 2 (Gate G-TL Q6): notify-only hooks. Both windows are RIP-relative-free.
// PWTrackListView::ScrollImpl (0x323FC30): 15 B — a 14 B window would split `mov rbp,rsp`.
static constexpr uint64_t kRvaTlScrollImpl = 0x323FC30ULL;
static constexpr uint8_t  kPrologueTlScrollImpl[15] = {
    0x4C, 0x8B, 0xDC,                         // mov r11, rsp
    0x45, 0x89, 0x4B, 0x20,                   // mov [r11+20h], r9d
    0x55, 0x56, 0x57,                         // push rbp, rsi, rdi
    0x41, 0x56,                               // push r14
    0x48, 0x8B, 0xEC                          // mov rbp, rsp
};
// PWTimeLineView::UpdateDirtyFlags (0x2E02BE0): 14 B, reached synchronously through 0x2E02B30's call rax.
static constexpr uint64_t kRvaTlUpdateDirtyFlags = 0x2E02BE0ULL;
static constexpr uint8_t  kPrologueTlUpdateDirtyFlags[14] = {
    0x48, 0x89, 0x5C, 0x24, 0x08,             // mov [rsp+8], rbx
    0x48, 0x89, 0x7C, 0x24, 0x10,             // mov [rsp+10h], rdi
    0x55,                                     // push rbp
    0x48, 0x8B, 0xEC                          // mov rbp, rsp
};
// v3.5.9 / v3.7.2 Engine 50: Bit-Exact AVX2 Fast ViewportBilinear1Px (CSP 5.2.1.0 @ 0x34B5570, fixed from 6-arg 0x34B60F0!)
static constexpr uint64_t kRvaViewportBilinear1Px = 0x34B5570ULL;
static constexpr uint8_t  kPrologueViewportBilinear1Px[16] = {
    0x40, 0x53, 0x55, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x83, 0xEC, 0x30
};
// v3.5.12 Engine 52: MonitorInfo + DPI 500ms Cache (0x141B61450) - 17B branch-free, RIP-free
static constexpr uint64_t kRvaGetMonInfoDpi = 0x1B817B0ULL;
static constexpr uint8_t  kPrologueGetMonInfoDpi[15] = {
    0x48, 0x89, 0x5C, 0x24, 0x20, 0x55, 0x56, 0x57, 0x48, 0x8B, 0xEC, 0x48, 0x83, 0xEC, 0x70
};
// v3.5.12 Engine 53: High-Polling-Rate Window/Palette Drag Coalescer (CSP 5.2.1.0 @ 0x141E88D80) - 16B branch-free, RIP-free
static constexpr uint64_t kRvaDragHandler = 0x1E88D80ULL;
static constexpr uint8_t  kPrologueDragHandler[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x18,             // mov [rsp+18h], rbx
    0x55, 0x56, 0x57,                         // push rbp, rsi, rdi
    0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57 // push r12..r15
};
// v3.5.16: CSP Global Keyboard Shortcut PreTranslateMessage (0x141B1F9A0) - 15B branch-free, RIP-free
// Lets child Win32 EDIT controls inside the CSP Turbo window receive typing cleanly without triggering CSP shortcuts!
static constexpr uint64_t kRvaPreTranslateMsg = 0x1B3FA20ULL;
static constexpr uint8_t  kProloguePreTranslateMsg[15] = {
    0x40, 0x55, 0x57, 0x48, 0x8D, 0x6C, 0x24, 0xB1, 0x48, 0x81, 0xEC, 0xC8, 0x00, 0x00, 0x00
};
// Engine 56v2 (ScopedLock::Ctor @ 0x21908B0) REMOVED in v3.7.5:
// Proven root cause of 0xC0000374 STATUS_HEAP_CORRUPTION during Render Playback
// (CLIPStudioPaint.exe.36988.dmp: L1 @ 0x25AEF90 guards 0x1423449F0 unsynchronized
//  std::list<int32_t> at [folder+0x120], causing concurrent pop_front double-frees
//  of 0x18-byte nodes once size >= 100, plus L4a/L4b guard non-atomic flag writes).
// v3.5.28 Feature 8 (Experimental): Playback Mouse Scrubbing on Canvas
// 1) PWTimeLineController::StartPlayback (5.2.1.0 @ 0x142BB4190) - 15B clean prologue (0 RIP-rel)
static constexpr uint64_t kRvaTimelineCtrlStart = 0x2BB4190ULL;
static constexpr uint8_t  kPrologueTimelineCtrlStart[15] = {
    0x48, 0x89, 0x6C, 0x24, 0x10,             // mov [rsp+10h], rbp
    0x48, 0x89, 0x74, 0x24, 0x18,             // mov [rsp+18h], rsi
    0x48, 0x89, 0x7C, 0x24, 0x20              // mov [rsp+20h], rdi
};
// 2) PWTimeLinePlayer::OnTimerTick (0x143064500) - 16B clean prologue (0 RIP-rel)
static constexpr uint64_t kRvaTimelinePlayerTick = 0x30EFE20ULL;
static constexpr uint8_t  kPrologueTimelinePlayerTick[14] = {
    0x48, 0x8B, 0xC4, 0x48, 0x89, 0x58, 0x18, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55
};
// 3) Play/Stop Manager & Pre-Cache hooks (CSP 5.2.1.0, all 0-RIP-rel prologues):
static constexpr uint64_t kRvaPlayMgrStart = 0x2EE2BF0ULL;
static constexpr uint8_t  kProloguePlayMgrStart[18] = {
    0x40, 0x55, 0x53, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57,
    0x48, 0x8D, 0x6C, 0x24, 0xB8
};
static constexpr uint64_t kRvaPlayMgrStop = 0x2EE3C00ULL;
static constexpr uint8_t  kProloguePlayMgrStop[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x20, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57
};
static constexpr uint64_t kRvaPlayStartCmd = 0x2EE4CF0ULL;
static constexpr uint8_t  kProloguePlayStartCmd[18] = {
    0x48, 0x8B, 0xC4, 0x48, 0x89, 0x58, 0x18, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57
};
static constexpr uint64_t kRvaClearPreCache = 0x2508500ULL;
static constexpr uint8_t  kPrologueClearPreCache[15] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10, 0x57, 0x48, 0x83, 0xEC, 0x20
};
static constexpr uint64_t kRvaLoadPreCachedFrame = 0x2508870ULL;
static constexpr uint8_t  kPrologueLoadPreCachedFrame[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x18, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57
};
// v3.5.30 Feature 9 (Experimental): Redo Recovery (Bidirectional Undo Tree)
// 1) PWDoCommandStack::EraseRange (5.2.1.0 @ 0x141BEEEF0) - 15B clean prologue (0 RIP-rel)
static constexpr uint64_t kRvaStackEraseRange = 0x1BEEEF0ULL;
static constexpr uint8_t  kPrologueStackEraseRange[15] = {
    0x48, 0x89, 0x5C, 0x24, 0x08,             // mov [rsp+8], rbx
    0x48, 0x89, 0x6C, 0x24, 0x10,             // mov [rsp+10h], rbp
    0x48, 0x89, 0x74, 0x24, 0x18              // mov [rsp+18h], rsi
};
// 2) PWCanvasModel::~PWCanvasModel body (5.2.1.0 @ 0x142A604E0) - 15B clean prologue (0 RIP-rel)
static constexpr uint64_t kRvaCanvasModelDtor = 0x2A604E0ULL;
static constexpr uint8_t  kPrologueCanvasModelDtor[15] = {
    0x48, 0x89, 0x5C, 0x24, 0x08,             // mov [rsp+8], rbx
    0x48, 0x89, 0x74, 0x24, 0x10,             // mov [rsp+10h], rsi
    0x57,                                     // push rdi
    0x48, 0x83, 0xEC, 0x20                    // sub rsp, 20h
};
// 3) PWDoCommandStack::~PWDoCommandStack (5.2.1.0 @ 0x140596F80) - 15B clean prologue (0 RIP-rel)
static constexpr uint64_t kRvaStackDtor = 0x0596F80ULL;
static constexpr uint8_t  kPrologueStackDtor[15] = {
    0x48, 0x89, 0x5C, 0x24, 0x08,             // mov [rsp+8], rbx
    0x48, 0x89, 0x6C, 0x24, 0x10,             // mov [rsp+10h], rbp
    0x48, 0x89, 0x74, 0x24, 0x18              // mov [rsp+18h], rsi
};
// Feature 10 (v3.5.34, Experimental): Temporary Timeline Loop Points
// 1) PWTimeControllBarView::Draw (5.2.1.0 @ 0x14302B820) - 16B clean prologue (0 RIP-rel)
static constexpr uint64_t kRvaTlRulerDraw = 0x302B820ULL;
static constexpr uint8_t  kPrologueTlRulerDraw[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x18,             // mov [rsp+18h], rbx
    0x55,                                     // push rbp
    0x56,                                     // push rsi
    0x57,                                     // push rdi
    0x41, 0x54,                               // push r12
    0x41, 0x55,                               // push r13
    0x41, 0x56,                               // push r14
    0x41, 0x57                                // push r15
};
// 2) PWTimeLineLayoutView::Draw (5.2.1.0 @ 0x142E05500) - 21B clean prologue (0 RIP-rel)
static constexpr uint64_t kRvaTlLayoutDraw = 0x2E05500ULL;
static constexpr uint8_t  kPrologueTlLayoutDraw[21] = {
    0x48, 0x89, 0x5C, 0x24, 0x18,             // mov [rsp+18h], rbx
    0x48, 0x89, 0x6C, 0x24, 0x20,             // mov [rsp+20h], rbp
    0x56,                                     // push rsi
    0x57,                                     // push rdi
    0x41, 0x56,                               // push r14
    0x48, 0x81, 0xEC, 0x90, 0x00, 0x00, 0x00  // sub rsp, 90h
};
// Experimental (General): URLayerListView::Draw (5.2.1.0 @ 0x140AD6200) = URLayerListView vtable
// (0x4B96630) slot 45 - draws the Layer palette eye column. 16B clean prologue (0 RIP-rel).
static constexpr uint64_t kRvaLayerListDraw = 0xAD6200ULL;
static constexpr uint8_t  kPrologueLayerListDraw[16] = {
    0x48, 0x8B, 0xC4,                         // mov rax, rsp
    0x48, 0x89, 0x58, 0x18,                   // mov [rax+18h], rbx
    0x55,                                     // push rbp
    0x56,                                     // push rsi
    0x57,                                     // push rdi
    0x41, 0x54,                               // push r12
    0x41, 0x55,                               // push r13
    0x41, 0x56                                // push r14
};
// Feature 12 (v3.7.0, Experimental): Timeline Folder Ctrl/Alt Click
// PWTimeLineController::SetTrackOpenImpl (5.2.1.0 @ 0x142BBDDA0) - 15B clean prologue (0 RIP-rel)
static constexpr uint64_t kRvaTlSetTrackOpenImpl = 0x2BBDDA0ULL;
static constexpr uint8_t  kPrologueTlSetTrackOpenImpl[15] = {
    0x48, 0x89, 0x5C, 0x24, 0x08,             // mov [rsp+8], rbx
    0x4C, 0x89, 0x44, 0x24, 0x18,             // mov [rsp+18h], r8
    0x48, 0x89, 0x54, 0x24, 0x10              // mov [rsp+10h], rdx
};
// v3.7.3 Wave B (CSP 5.2.1.0 byte-verified RVAs & prologues)
static constexpr uint64_t kRvaFloodFillExecute = 0x278D080ULL;
static constexpr uint8_t  kPrologueFloodFillExecute[15] = {
    0x40, 0x53, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x48, 0x81, 0xEC, 0x80, 0x00, 0x00, 0x00
};
// v3.7.65 Experimental (Smart Fill Retro-Active Unfill): PWFillTool::CommitFill (5.2.1.0 @ 0x14319A820) - 18B clean prologue (0 RIP-rel)
static constexpr uint64_t kRvaFillToolCommit = 0x319A820ULL;
static constexpr uint8_t  kPrologueFillToolCommit[18] = {
    0x48, 0x89, 0x5C, 0x24, 0x18,             // mov [rsp+18h], rbx
    0x48, 0x89, 0x74, 0x24, 0x20,             // mov [rsp+20h], rsi
    0x55, 0x57, 0x41, 0x54, 0x41, 0x56, 0x41, 0x57 // push rbp/rdi/r12/r14/r15
};
// v1.0.2 Experimental (Smart Fill Ctrl+Shift Quick Unfill): PWModifierKeyTable lookup hooks (5.2.1.0, 15B RIP-free each)
static constexpr uint64_t kRvaModifierLookupActions = 0x2C0A470ULL;
static constexpr uint8_t  kPrologueModifierLookupActions[15] = {
    0x48, 0x89, 0x5C, 0x24, 0x08,             // mov [rsp+8], rbx
    0x44, 0x89, 0x44, 0x24, 0x18,             // mov [rsp+18h], r8d
    0x48, 0x89, 0x54, 0x24, 0x10              // mov [rsp+10h], rdx
};
static constexpr uint64_t kRvaModifierLookupShiftAction = 0x2C0A610ULL;
static constexpr uint8_t  kPrologueModifierLookupShiftAction[15] = {
    0x48, 0x89, 0x5C, 0x24, 0x08,             // mov [rsp+8], rbx
    0x48, 0x89, 0x6C, 0x24, 0x18,             // mov [rsp+18h], rbp
    0x48, 0x89, 0x54, 0x24, 0x10              // mov [rsp+10h], rdx
};
static constexpr uint64_t kRvaModifierResolveToolShift = 0x2C0AB70ULL;
static constexpr uint8_t  kPrologueModifierResolveToolShift[15] = {
    0x48, 0x89, 0x5C, 0x24, 0x08,             // mov [rsp+8], rbx
    0x48, 0x89, 0x74, 0x24, 0x10,             // mov [rsp+10h], rsi
    0x48, 0x89, 0x7C, 0x24, 0x20              // mov [rsp+20h], rdi
};
static constexpr uint64_t kRvaBrushMergeAlpha15to8 = 0x326A670ULL;
static constexpr uint8_t  kPrologueBrushMergeAlpha15to8[19] = {
    0x40, 0x55, 0x53, 0x56, 0x57, 0x41, 0x54, 0x41, 0x56, 0x41, 0x57,
    0x48, 0x8D, 0xAC, 0x24, 0xF0, 0xFD, 0xFF, 0xFF
};
static constexpr uint64_t kRvaMipmapDownsample8bit = 0x3471460ULL;
static constexpr uint8_t  kPrologueMipmapDownsample8bit[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x44, 0x89, 0x4C, 0x24, 0x20, 0x44, 0x89, 0x44, 0x24, 0x18, 0x55
};
static constexpr uint64_t kRvaTlInvalidatePlayhead = 0x323D630ULL;
static constexpr uint8_t  kPrologueTlInvalidatePlayhead[16] = {
    0x40, 0x53, 0x48, 0x83, 0xEC, 0x30, 0x48, 0x8B, 0x81, 0x60, 0x02, 0x00, 0x00, 0x48, 0x8B, 0xD9
};
static constexpr uint64_t kRvaIccParametricApply = 0x3B373B0ULL;
static constexpr uint8_t  kPrologueIccParametricApply[14] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x40, 0x0F, 0xB7, 0x41, 0x1C
};
// v3.7.7 Experimental Engines (CSP 5.2.1.0 byte-verified RVAs & RIP-free prologues)
// Engine 67: DrawTimelineCelLabel (0x143021710) - 18B clean prologue (0 RIP-rel)
static constexpr uint64_t kRvaDrawTimelineCelLabel = 0x3021710ULL;
static constexpr uint8_t  kPrologueDrawTimelineCelLabel[18] = {
    0x40, 0x55, 0x53, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57,
    0x48, 0x8D, 0x6C, 0x24, 0x88
};
// Engine 68: ViewportBilinearResample (0x1434C4A80) - 15B clean prologue (0 RIP-rel)
static constexpr uint64_t kRvaViewportBilinearResample = 0x34C4A80ULL;
static constexpr uint8_t  kPrologueViewportBilinearResample[15] = {
    0x48, 0x8B, 0xC4, 0x55, 0x53, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57
};
// v3.7.34 Engine 26 Live: ViewportNearestResampleLive (0x1434CE130, TransformBltFunctor<4,8,0,0,0,0>) - 15B clean prologue
static constexpr uint64_t kRvaViewportNearestLive = 0x34CE130ULL;
static constexpr uint8_t  kPrologueViewportNearestLive[15] = {
    0x48, 0x8B, 0xC4, 0x53, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57
};
// v3.7.34 Engine 70 (Experimental): ViewportAreaBoxResample (0x1434CBFD0, TransformBltFunctor<4,8,0,2,1,0>) - 15B clean prologue
static constexpr uint64_t kRvaViewportAreaBoxResample = 0x34CBFD0ULL;
static constexpr uint8_t  kPrologueViewportAreaBoxResample[15] = {
    0x48, 0x8B, 0xC4, 0x55, 0x53, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57
};
// v3.8.5 Engine 70b (Experimental): ViewportAreaBoxDownscale (0x1434C6590, TransformBltFunctor<4,8,0,3,0,0/1>) - 15B clean prologue
static constexpr uint64_t kRvaViewportAreaBoxDownscale = 0x34C6590ULL;
static constexpr uint8_t  kPrologueViewportAreaBoxDownscale[15] = {
    0x48, 0x8B, 0xC4, 0x55, 0x53, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57
};
// v3.7.43 Engine 73 (Experimental): PWCanvasGuideObjectView Structural Guide-Layer Filter Cache (5x clean RIP-free prologues)
static constexpr uint64_t kRvaLayerIterNext = 0x24320C0ULL;
static constexpr uint8_t  kPrologueLayerIterNext[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x6C, 0x24, 0x18, 0x56, 0x57, 0x41, 0x54, 0x41, 0x56
};
static constexpr uint64_t kRvaGuideRulerDraw = 0x2E87350ULL;
static constexpr uint8_t  kPrologueGuideRulerDraw[15] = {
    0x48, 0x8B, 0xC4, 0x55, 0x53, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57
};
static constexpr uint64_t kRvaGuideFrameLineDraw = 0x2E90BB0ULL;
static constexpr uint8_t  kPrologueGuideFrameLineDraw[15] = {
    0x48, 0x8B, 0xC4, 0x55, 0x53, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57
};
static constexpr uint64_t kRvaGuide2DCamDraw = 0x2E95A90ULL;
static constexpr uint8_t  kPrologueGuide2DCamDraw[16] = {
    0x40, 0x55, 0x53, 0x56, 0x57, 0x41, 0x54, 0x41, 0x56, 0x41, 0x57, 0x48, 0x8D, 0x6C, 0x24, 0x80
};
static constexpr uint64_t kRvaGuideAnimFrameDraw = 0x2E990B0ULL;
static constexpr uint8_t  kPrologueGuideAnimFrameDraw[21] = {
    0x40, 0x55, 0x53, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57,
    0x48, 0x8D, 0xAC, 0x24, 0x08, 0xFF, 0xFF, 0xFF
};
// v3.7.44 Engine 73 (5th Guide Object): PWAnimationLocusGuideObject::Draw (0x142E961F0, 21B clean RIP-free prologue)
static constexpr uint64_t kRvaGuideAnimLocusDraw = 0x2E961F0ULL;
static constexpr uint8_t  kPrologueGuideAnimLocusDraw[21] = {
    0x40, 0x55, 0x53, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57,
    0x48, 0x8D, 0xAC, 0x24, 0x78, 0xFF, 0xFF, 0xFF
};
// Bug K (Issue #113): PWCanvasGuideObjectView::Draw (0x142E81E70, 16B clean RIP-free prologue)
// Forces full guide-overlay redraw on settle when overlay offscreens were skipped during GPU pan/zoom.
static constexpr uint64_t kRvaGuideViewDraw = 0x2E81E70ULL;
static constexpr uint8_t  kPrologueGuideViewDraw[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x18, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57
};
// v3.7.45 Engine 74 (Experimental): PWInputStabilizer::PushPoint (0x141B7EB20, 21B clean RIP-free prologue)
static constexpr uint64_t kRvaInputStabilizerPush = 0x1B7EB20ULL;
static constexpr uint8_t  kPrologueInputStabilizerPush[21] = {
    0x40, 0x53, 0x55, 0x57, 0x41, 0x57, 0x48, 0x81, 0xEC, 0xC8, 0x00, 0x00, 0x00,
    0x0F, 0x29, 0xB4, 0x24, 0x90, 0x00, 0x00, 0x00
};
// v3.7.46 Engine 76 (Experimental / Brush & Input Turbo): LayerPropSet::Contains (0x1425A6F50, 15B)
// & LayerPropSet::CollectTree (0x1425AA1E0, 15B) — eliminates 33.5% O(N*M) brush WM_PAINT PropBag walk!
static constexpr uint64_t kRvaLayerPropSetContains = 0x25A6F50ULL;
static constexpr uint8_t  kPrologueLayerPropSetContains[15] = {
    0x48, 0x89, 0x5C, 0x24, 0x18, 0x48, 0x89, 0x74, 0x24, 0x20, 0x48, 0x89, 0x54, 0x24, 0x10
};
static constexpr uint64_t kRvaLayerPropSetCollect = 0x25AA1E0ULL;
static constexpr uint8_t  kPrologueLayerPropSetCollect[15] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x6C, 0x24, 0x18, 0x48, 0x89, 0x54, 0x24, 0x10
};
// v3.7.51 Engine 27v3 (Experimental / Brush & Input Turbo): TileCursor::LockCurrentTile (0x1434AE200, 15B RIP-free)
// Skips redundant AVX2 zero-fill of read-only fallback & 1-bit->8-bit scratch buffers (10.3% of brush UI thread!).
static constexpr uint64_t kRvaTileCursorLockCurrent = 0x34AE200ULL;
static constexpr uint8_t  kPrologueTileCursorLockCurrent[15] = {
    0x48, 0x89, 0x5C, 0x24, 0x18, 0x55, 0x56, 0x57, 0x48, 0x83, 0xEC, 0x50, 0x41, 0x8B, 0xE8
};
// v3.7.52 Engine 72v2 (Experimental / D3D11 Hardware GPU Direct Viewport): CanvasViewRenderer::Paint (0x142508AE0, 16B RIP-free)
static constexpr uint64_t kRvaCanvasViewPaint = 0x2508AE0ULL;
static constexpr uint8_t  kPrologueCanvasViewPaint[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x20, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57
};
// v3.7.53 Engine 72v2b (Experimental / 60Hz Ruler Cache Pacer during GPU VP): CanvasRulerView::RebuildCache (0x142FEF6C0, 18B RIP-free)
static constexpr uint64_t kRvaCanvasRulerRebuild = 0x2FEF6C0ULL;
static constexpr uint8_t  kPrologueCanvasRulerRebuild[18] = {
    0x40, 0x53, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x56, 0x41, 0x57, 0x48, 0x81, 0xEC, 0x80, 0x00, 0x00, 0x00
};

static const wchar_t* resolve_ini_path() {
    if (GetFileAttributesW(paths::ini_primary_path()) != INVALID_FILE_ATTRIBUTES) {
        return paths::ini_primary_path();
    }
    if (GetFileAttributesW(paths::ini_fallback_path()) != INVALID_FILE_ATTRIBUTES) {
        return paths::ini_fallback_path();
    }
    return paths::ini_primary_path();
}

struct PWDuration {
    void*   vtable;
    int64_t nanoseconds;
};

using PWBlockRenderFn    = void(__fastcall*)(PWBlockRender*);
using SwapCompressFn     = void*(__fastcall*)(void* self, void* dst, uint32_t* dst_len_inout, const void* src, uint32_t src_len);
using SwapDecompressFn   = void(__fastcall*)(void* self, void* dst, uint32_t dst_len, const void* src);
using TimelineStartFn      = void(__fastcall*)(void* self, int32_t a2, int32_t a3, int32_t a4);
using TimelineDtorFn       = void*(__fastcall*)(void* self, uint32_t flags);
using TimelineStopThreadFn = void(__fastcall*)(void* self);
using UxMsDisposeFn        = void(__fastcall*)(void* ctrl);
using TimerStartImplFn     = void(__fastcall*)(void* timer, int32_t event_id, PWDuration* interval, void* callback);
using TimerStopFn          = void(__fastcall*)(void* timer, int32_t event_id);
using Bilinear4PxFn        = void(__fastcall*)(uint32_t*, uint8_t*, const uint32_t*, const uint8_t*, const int32_t*);
using ViewportAreaBox4PxFn = void(__fastcall*)(uint32_t*, uint8_t*, const uint32_t*, const uint8_t*, const int32_t*, int32_t);
using Bilinear4HelperFn    = __m128i(__fastcall*)(const __m128i*, const __m128i*, const __m128i*, float);
using ParallelForFn        = void(__fastcall*)(int32_t count, void* boost_fn);
using SpinLockLockFn       = ScopedYieldLock*(__fastcall*)(ScopedYieldLock*, int32_t*, int32_t);
using SpinLockUncondFn     = ScopedYieldLock*(__fastcall*)(ScopedYieldLock*, int32_t*);
using SpinLockRetryNFn     = ScopedYieldLock*(__fastcall*)(ScopedYieldLock*, int32_t*, int32_t, int32_t);
using BrushToolMouseFn     = uint64_t(__fastcall*)(void*, void*, void*, void*);
using SetCursorFn          = HCURSOR(WINAPI*)(HCURSOR hCursor);
using TlTrackEffColorFn    = void(__fastcall*)(void* track, uint8_t* out_opt_color);
using TlFindTrackByLayerFn = BoostSharedPtr*(__fastcall*)(void* tl_mgr, BoostSharedPtr* out_track, BoostSharedPtr* layer_sp);
using TlLayerEffColorFn    = uint8_t*(__fastcall*)(uint8_t* out_opt_color, BoostSharedPtr* layer_sp);

static InlineHookX64       g_block_render_hook;
static InlineHookX64       g_swap_compress_hook;
static InlineHookX64       g_swap_decompress_hook;
static InlineHookX64       g_timeline_start_hook;
static InlineHookX64       g_timeline_dtor_hook;
static InlineHookX64       g_timeline_stop_thread_hook;
static InlineHookX64       g_timer_start_hook;
static InlineHookX64       g_timer_stop_hook;
static InlineHookX64       g_ux_draw_hook;
static InlineHookX64       g_ux_dtor_hook;
static InlineHookX64       g_sqlite_open_hook;
static InlineHookX64       g_dyncast_loop_hook;
static InlineHookX64       g_bilinear_4px_hook;
static InlineHookX64       g_viewport_area_box_4px_hook;
static InlineHookX64       g_bilinear4_helper_hook;
static InlineHookX64       g_gdi_text_hook;
static InlineHookX64       g_gdi_measure_hook;
static InlineHookX64       g_show_window_hook;
static InlineHookX64       g_win_from_pt_hook;
static InlineHookX64       g_descendant_hook;
static InlineHookX64       g_parallel_for_hook;
static InlineHookX64       g_composite_stack_hook;
static InlineHookX64       g_line_alpha_zero_hook;
static InlineHookX64       g_screen_blit_hook;
static InlineHookX64       g_sqlite_winaccess_hook;
static InlineHookX64       g_invalidate_rect_hook;
static InlineHookX64       g_tooltip_add_hook;
static InlineHookX64       g_get_slate_hook;
static InlineHookX64       g_ensure_table_cols_hook;
static InlineHookX64       g_prefdb_drop_write1_hook;
static InlineHookX64       g_prefdb_write2_hook;
static InlineHookX64       g_sym_id_get_hook;
static InlineHookX64       g_sym_id_eq_hook;
static InlineHookX64       g_sym_id_neq_hook;
static InlineHookX64       g_find_layer_item_hook;
static InlineHookX64       g_spinlock_hook;
static InlineHookX64       g_spinlock_uncond_hook;
static InlineHookX64       g_spinlock_retry_hook;
static InlineHookX64       g_brush_mouse_down_hook;
static InlineHookX64       g_brush_mouse_up_hook;
static InlineHookX64       g_brush_mouse_drag_hook;
static InlineHookX64       g_brush_update_sl_preview_hook;
static InlineHookX64       g_tool_mgr_update_cursor_hook;
static InlineHookX64       g_brush_draw_straight_line_hook;
static InlineHookX64       g_stroke_finish_points_hook;
static InlineHookX64       g_tool_ctx_is_mod_active_hook;
static InlineHookX64       g_tb_place_buttons_hook;
static InlineHookX64       g_tb_notify_changed_hook;
static InlineHookX64       g_tb_save_default_hook;
static InlineHookX64       g_set_param_slength_hook;
static InlineHookX64       g_set_param_slength_vd_hook;
static InlineHookX64       g_brush_size_drag_hook;
static InlineHookX64       g_tool_opt_do_layout_hook;
static InlineHookX64       g_booth_ondrop_hook;
static InlineHookX64       g_booth_execdrop_hook;
static InlineHookX64       g_dock_childrem_hook;
static InlineHookX64       g_booth_set_collapse_hook;
static InlineHookX64       g_viewport_nearest_hook;
static InlineHookX64       g_virt_alloc_hook;
static InlineHookX64       g_virt_free_hook;
static InlineHookX64       g_tile_cursor_lock_hook;
using TileCursorLockCurrentFn = void(__fastcall*)(void* cursor, void* offscreen, int32_t is_write);
static TileCursorLockCurrentFn g_orig_tile_cursor_lock = nullptr;
static InlineHookX64       g_tile_unlock_write_hook;
static InlineHookX64       g_pref_domodal_hook;
static InlineHookX64       g_pref_layout_hook;
static InlineHookX64       g_pref_update_page_hook;
static InlineHookX64       g_canvas_setcur_hook;
static InlineHookX64       g_layer_mgr_setcur_hook;
static InlineHookX64       g_get_auto_action_menu_hook;
static InlineHookX64       g_cmd_inner_hook;
static InlineHookX64       g_select_subtool_hook;
static InlineHookX64       g_tool_prop_notify_hook;
static InlineHookX64       g_pwzlib_inflate_hook;
static InlineHookX64       g_pwzlib_adler32_hook;
static InlineHookX64       g_pwfile_create_hook;
static InlineHookX64       g_add_font_loop_hook;
static InlineHookX64       g_db_chunk_open_hook;
static InlineHookX64       g_db_chunk_close_hook;
static InlineHookX64       g_undo_notify1_hook;
static InlineHookX64       g_undo_notifyb_hook;
static InlineHookX64       g_autorec_timer_hook;
static InlineHookX64       g_copy3d_readback_hook;
static InlineHookX64       g_read_chunk_slot_hook;
static InlineHookX64       g_exec_chunk_sql_rw_hook;
static InlineHookX64       g_sqlite_close_hook;
static InlineHookX64       g_ancestor_flag_hook;
static InlineHookX64       g_offscreen_bounds_hook;
static InlineHookX64       g_uniform_tile_hook;
static InlineHookX64       g_area_resample_hook;
static InlineHookX64       g_bilinear_resample_hook;
static InlineHookX64       g_bicubic_resample_hook;
static InlineHookX64       g_resample_rect_hook;
static InlineHookX64       g_sql_schema_pair_hook;
static InlineHookX64       g_ui_widget_vis_hook;
static InlineHookX64       g_timeline_emit_frame_hook;
static InlineHookX64       g_timeline_set_frame_hook;
static InlineHookX64       g_timeline_get_frame_hook;
static InlineHookX64       g_update_toolprop_hook;
static InlineHookX64       g_rebuild_toolopt_hook;
static InlineHookX64       g_apply_workspace_hook;
static InlineHookX64       g_save_dock_placement_hook;
static InlineHookX64       g_render3d_offscreen_hook;
static InlineHookX64       g_render3d_preview_hook;
static InlineHookX64       g_tile_iter_init_hook;
static InlineHookX64       g_canvas_set_zoom_hook;
static InlineHookX64       g_canvas_set_rot_hook;
static InlineHookX64       g_rotate_tool_down_hook;
static InlineHookX64       g_rotate_tool_drag_hook;
static InlineHookX64       g_pwoff_clear_rect_hook;
static InlineHookX64       g_draw_overlay_px_hook;
static InlineHookX64       g_pwoff_comp_rect_hook;
static InlineHookX64       g_pwoff_fill_rect_hook;
static InlineHookX64       g_prop_bag_int_hook;
static InlineHookX64       g_pwoff_copy_rect_hook;
static InlineHookX64       g_draw_overlay_line_hook;
static InlineHookX64       g_draw_overlay_int_line_hook;
static InlineHookX64       g_fill_tile_subrect_hook;
static InlineHookX64       g_fill_tile_full_hook;
static InlineHookX64       g_3d_readback_begin_hook;
static InlineHookX64       g_3d_resize_fbo_main_hook;
static InlineHookX64       g_3d_resize_fbo_simple_hook;
static InlineHookX64       g_tile_slab_lock_slot_hook;
static InlineHookX64       g_tile_slab_swap_in_hook;
static InlineHookX64       g_tile_slab_swap_out_hook;
static InlineHookX64       g_render_precache_frame_hook;
static InlineHookX64       g_clear_precache_hook;
static InlineHookX64       g_load_precached_frame_hook;
static InlineHookX64       g_play_mgr_start_hook;
static InlineHookX64       g_play_mgr_stop_hook;
static InlineHookX64       g_play_start_cmd_hook;
static InlineHookX64       g_pwoff_lock_tile_hook;
static InlineHookX64       g_tl_track_eff_color_hook;
static InlineHookX64       g_tl_find_track_hook;
static InlineHookX64       g_tl_layer_eff_color_hook;
static InlineHookX64       g_tl_track_clip_draw_hook;
static InlineHookX64       g_tl_scroll_impl_hook;      // Engine 83 PR 2 (notify-only)
static InlineHookX64       g_tl_update_dirty_hook;     // Engine 83 PR 2 (notify-only)
static InlineHookX64       g_viewport_bilinear_1px_hook;
static InlineHookX64       g_mon_dpi_hook;
static InlineHookX64       g_drag_handler_hook;
static InlineHookX64       g_pretranslate_msg_hook;
static InlineHookX64       g_timeline_ctrl_start_hook;
static InlineHookX64       g_timeline_player_tick_hook;
static TimelineCtrlStartFn  g_orig_timeline_ctrl_start  = nullptr;
static TimelinePlayerTickFn g_orig_timeline_player_tick = nullptr;
static PlaybackScrubEngine  g_playback_scrub;
static InlineHookX64        g_stack_erase_range_hook;
static InlineHookX64        g_canvas_model_dtor_hook;
static InlineHookX64        g_stack_dtor_hook;
static StackEraseRangeFn    g_orig_stack_erase_range    = nullptr;
static CanvasModelDtorFn    g_orig_canvas_model_dtor    = nullptr;
static StackDtorFn          g_orig_stack_dtor           = nullptr;
static RedoRecoveryEngine   g_redo_recovery;
static InlineHookX64        g_tl_ruler_draw_hook;
static InlineHookX64        g_tl_layout_draw_hook;
static TimelineRulerDrawFn  g_orig_tl_ruler_draw        = nullptr;
static TimelineLayoutDrawFn g_orig_tl_layout_draw       = nullptr;
// Experimental (General): Dim eye icon on empty layers (URLayerListView::Draw)
using LayerListDrawFn = void(__fastcall*)(void* view, void* gc);
static InlineHookX64        g_layer_list_draw_hook;
static LayerListDrawFn      g_orig_layer_list_draw      = nullptr;
static EmptyLayerEyeEngine    g_empty_eye;
static EmptyLayerEyeView      g_empty_eye_view;
static EmptyEyeMsgHost        g_empty_eye_msg;
static std::atomic<void*>     g_empty_eye_last_view{nullptr};
static std::atomic<bool>      g_empty_eye_force_repaint{false};
static std::atomic<bool>      g_empty_eye_stroke_notified{false};
static std::atomic<uint64_t>  g_empty_eye_content_seq{1u};
static std::atomic<uint64_t>  g_empty_eye_last_drag_post_ms{0u};
static int32_t                g_empty_eye_draw_depth = 0;
static bool                   g_empty_eye_bound      = false;
static void empty_eye_on_settings_changed() noexcept;
static void empty_eye_on_content_changed() noexcept;
static void empty_eye_on_tile_write(const void* te, bool brush_down_now) noexcept;
static TimelineTempLoopEngine g_temp_loop;
static LayerSelectPopup        g_layer_select_popup;
static CommandBarGroupsEngine  g_cmdbar_groups;
static BrushSizeLockEngine     g_brush_size_lock;
static VerticalPanelDockEngine g_vertical_panel_dock;
static InlineHookX64             g_tl_set_track_open_hook;
static TimelineSetTrackOpenImplFn g_orig_tl_set_track_open = nullptr;
static TimelineFolderClickEngine g_tl_folder_click;
static InlineHookX64        g_canvas_get_scale_hook;
static CanvasGetScaleFn     g_orig_canvas_get_scale     = nullptr;

using SqliteCloseImplFn      = int(__fastcall*)(void* db, int force_zombie);
using TimelineEmitFrameFn    = void(__fastcall*)(void* player, double frame, int32_t stop_first);
using TimelineSetFrameFn     = void(__fastcall*)(void* tl, double frame);
using ApplyWorkspaceFn       = uint64_t(__fastcall*)(void* ur_app, void* a2, int32_t a3, void* a4);
using SaveDockPlacementFn    = uint64_t(__fastcall*)(void* ur_app, void* out_pwdata);
using Render3DToOffscreenFn  = uint64_t(__fastcall*)(
    void* layer_sp, void* scene_sp, void** dst_off_sp, const int32_t* dirty_rect,
    const double* offset_xy, void* a6, double scale, int32_t render_id, int32_t mode_flag, void* progress_sp
);
using Render3DPreviewFn      = uint64_t(__fastcall*)(
    void* a1, void* a2, void** dst_off_sp, const int32_t* dirty_rect,
    uint64_t a5, uint64_t a6, uint64_t a7, uint64_t a8
);
using TileIteratorInitFn     = void(__fastcall*)(void* iter, void* offscreen, const int32_t* rect, int32_t clamp_to_rect);

using Copy3DReadbackFn = int32_t(__fastcall*)(
    const int32_t* mode_obj,
    void**         dst_offscreen_sp,
    int32_t        src_w,
    int32_t        src_h,
    const uint8_t* src_rgba,
    const int32_t* dst_rect
);

static PWBlockRenderFn     g_orig_block_render     = nullptr;
static SwapCompressFn      g_orig_swap_compress    = nullptr;
static SwapDecompressFn    g_orig_swap_decompress  = nullptr;
static TimelineStartFn     g_orig_timeline_start   = nullptr;
static TimelineDtorFn      g_orig_timeline_dtor    = nullptr;
static TimerStartImplFn    g_orig_timer_start      = nullptr;
static TimerStopFn         g_orig_timer_stop       = nullptr;
static UXDrawFn            g_orig_ux_draw          = nullptr;
static UXDtorFn            g_orig_ux_dtor          = nullptr;
static SqliteOpenV2Fn      g_orig_sqlite_open      = nullptr;
static NotifyLoopFn        g_orig_dyncast_loop     = nullptr;
static Bilinear4PxFn        g_orig_bilinear_4px          = nullptr;
static ViewportAreaBox4PxFn g_orig_viewport_area_box_4px = nullptr;
static Bilinear4HelperFn    g_orig_bilinear4_helper      = nullptr;
static GDITextRenderFn     g_orig_gdi_text         = nullptr;
static GDITextMeasureFn    g_orig_gdi_measure      = nullptr;
static ShowWindowInnerFn   g_orig_show_window      = nullptr;
static ShowWindowTailFn    g_fn_show_window_tail   = nullptr;
static WinFromPtFn         g_orig_win_from_pt      = nullptr;
static IsDescendantLayerFn g_orig_descendant       = nullptr;
static ParallelForFn       g_orig_parallel_for     = nullptr;
static CompositeStackFn    g_orig_composite_stack  = nullptr;
static DrawLineAlphaZeroFn g_orig_line_alpha_zero  = nullptr;
static LockSeekFn          g_fn_lock_seek          = nullptr;
static ScreenBlitFn        g_orig_screen_blit      = nullptr;
static StretchDIBitsFn     g_orig_StretchDIBits    = nullptr;
static SelectClipRgnFn       g_orig_SelectClipRgn     = nullptr;
using SetClassLongPtrWFn = ULONG_PTR(WINAPI*)(HWND, int, LONG_PTR);
static SetClassLongPtrWFn    g_orig_SetClassLongPtrW  = nullptr;
static SqliteWinAccessFn     g_orig_sqlite_winaccess  = nullptr;
static InvalidateRectInnerFn g_orig_invalidate_rect   = nullptr;
static TooltipAddFn          g_orig_tooltip_add       = nullptr;
static GetSlateScalingFn     g_orig_get_slate         = nullptr;
static EnsureTableColsFn     g_orig_ensure_table_cols = nullptr;
static PrefDbDropOrWriteFn   g_orig_prefdb_drop_write1 = nullptr;
static PrefDbWrite2Fn        g_orig_prefdb_write2     = nullptr;
static SymIdGetFn            g_orig_sym_id_get        = nullptr;
static SymIdCmpFn            g_orig_sym_id_eq         = nullptr;
static SymIdCmpFn            g_orig_sym_id_neq        = nullptr;
static FindLayerItemFn       g_orig_find_layer_item   = nullptr;
static SpinLockLockFn        g_orig_spinlock          = nullptr;
static ViewportNearestFn     g_orig_viewport_nearest  = nullptr;
static void(__fastcall*      g_fn_tb_unlock)(void*)   = nullptr;
static void(__fastcall*      g_fn_rw_unlock)(void*)   = nullptr;
static PrefDoModalFn         g_orig_pref_domodal      = nullptr;
static PrefLayoutAndInitFn   g_orig_pref_layout       = nullptr;
static PrefUpdatePageFn      g_orig_pref_update_page  = nullptr;
using CanvasModelSetCurLayerFn = void(__fastcall*)(void* canvas_model, BoostSharedPtr* layer_byval, int32_t clear_others, int32_t skip_flag);
using GetAutoActionMenuFn      = BoostSharedPtr*(__fastcall*)(void* mgr, BoostSharedPtr* out_menu_sp);
using CmdInnerFn               = int32_t(__fastcall*)(void* cmd_mgr, uint32_t evt_id, uint32_t sub_id, uint32_t flags);
static CanvasModelSetCurLayerFn g_orig_canvas_setcur_layer  = nullptr;
static LayerMgrSetCurFn         g_orig_layer_mgr_cur        = nullptr;
static GetAutoActionMenuFn      g_orig_get_auto_action_menu = nullptr;
static CmdInnerFn               g_orig_cmd_inner            = nullptr;
static SelectSubToolFn       g_orig_select_subtool    = nullptr;
using ToolPropNotifyFn = void(__fastcall*)(void* tm, int32_t prop_id, BoostSharedPtr* vd_byval);
static ToolPropNotifyFn      g_orig_tool_prop_notify  = nullptr;
static PWZLibInflateCoreFn   g_orig_pwzlib_inflate    = nullptr;
static PWZLibAdler32Fn       g_orig_pwzlib_adler32    = nullptr;
static PWFileCreateWrapperFn g_orig_pwfile_create     = nullptr;
static CreateFileWFn         g_orig_CreateFileW       = nullptr;
static AddFontResourceLoopFn g_orig_add_font_loop     = nullptr;
static DbChunkOpenFn         g_orig_db_chunk_open     = nullptr;
static DbChunkCloseFn        g_orig_db_chunk_close    = nullptr;
static UndoNotify1Fn         g_orig_undo_notify1      = nullptr;
static UndoNotifyBFn         g_orig_undo_notifyb      = nullptr;
static AutoRecTimerFn        g_orig_autorec_timer     = nullptr;
static Copy3DReadbackFn      g_orig_copy3d_readback   = nullptr;
static ReadChunkSlotFn       g_orig_read_chunk_slot   = nullptr;
static ExecChunkSqlRwFn      g_orig_exec_chunk_sql_rw = nullptr;
static SqliteCloseImplFn     g_orig_sqlite_close      = nullptr;
static AncestorFlag16CFn     g_orig_ancestor_flag       = nullptr;
static OffscreenBoundsScanFn g_orig_offscreen_bounds    = nullptr;
static UniformTileCheckFn    g_orig_uniform_tile        = nullptr;
static AreaBoxResampleFn     g_orig_area_resample       = nullptr;
static BilinearResampleFn    g_orig_bilinear_resample   = nullptr;
static BicubicResampleFn     g_orig_bicubic_resample    = nullptr;
static ResampleRectFn        g_orig_resample_rect       = nullptr;
static SqlSchemaPairFindFn   g_orig_sql_schema_pair     = nullptr;
static UIWidgetTreeVisibleFn g_orig_ui_widget_vis       = nullptr;
static TimelineEmitFrameFn   g_orig_timeline_emit_frame = nullptr;
static UpdateToolPropViewFn  g_orig_update_toolprop     = nullptr;
static RebuildToolOptCtrlsFn g_orig_rebuild_toolopt     = nullptr;
static ApplyWorkspaceFn      g_orig_apply_workspace     = nullptr;
static SaveDockPlacementFn   g_orig_save_dock_placement = nullptr;
static Render3DToOffscreenFn g_orig_render3d_offscreen  = nullptr;
static Render3DPreviewFn     g_orig_render3d_preview    = nullptr;
static TileIteratorInitFn    g_orig_tile_iter_init      = nullptr;

static InlineHookX64         g_pwzlib_deflate_hook;
static PWZLibDeflateCoreFn   g_orig_pwzlib_deflate      = nullptr;
static ClipSaveTurboEngine   g_clip_save_turbo;
static std::atomic<uint64_t> g_swap_fast_zlib_calls{0};
static std::atomic<uint64_t> g_swap_fast_zlib_raw_bytes{0};
static std::atomic<uint64_t> g_swap_fast_zlib_comp_bytes{0};

#if defined(CSP_TURBO_SINGLE_DLL)
#  if __has_include("turbo_version_release.hpp")
#    include "turbo_version_release.hpp"
#  endif
#else
#  if __has_include("turbo_version.hpp")
#    include "turbo_version.hpp"
#  endif
#endif
#ifndef CSP_TURBO_VERSION_STR
#  define CSP_TURBO_VERSION_STR "3.7.46_dev_0"
#endif
static constexpr const char* kTurboVersionStr = CSP_TURBO_VERSION_STR;
// v3.7.43/44 Engine 73: Guide-Layer Structural Filter Cache hooks & runtime state (all 5 guide objects)
static InlineHookX64         g_layer_iter_next_hook;
static InlineHookX64         g_guide_ruler_draw_hook;
static InlineHookX64         g_guide_frame_line_draw_hook;
static InlineHookX64         g_guide_2d_cam_draw_hook;
static InlineHookX64         g_guide_anim_frame_draw_hook;
static InlineHookX64         g_guide_anim_locus_draw_hook;
using PWGuideViewDrawFn      = void(__fastcall*)(void* self, void* paint_dc);
static InlineHookX64         g_guide_view_draw_hook;
using LayerPropSetContainsFn = int32_t(__fastcall*)(const void* self, LayerSharedPtrByVal* layer_sp);
using LayerPropSetCollectFn  = void(__fastcall*)(const void* self, LayerSharedPtrByVal* layer_sp, void* out_vec);
static InlineHookX64         g_input_stab_push_hook;
static InlineHookX64         g_layer_propset_contains_hook;
static InlineHookX64         g_layer_propset_collect_hook;
static PWLayerIterNextFn     g_orig_layer_iter_next       = nullptr;
static PWGuideDrawFn         g_orig_guide_ruler_draw      = nullptr;
static PWGuideDrawFn         g_orig_guide_frame_line_draw = nullptr;
static PWGuideDrawFn         g_orig_guide_2d_cam_draw     = nullptr;
static PWGuideDrawFn         g_orig_guide_anim_frame_draw = nullptr;
static PWGuideDrawFn         g_orig_guide_anim_locus_draw = nullptr;
static PWGuideViewDrawFn     g_orig_guide_view_draw       = nullptr;
static PWInputStabilizerPushFn g_orig_input_stab_push     = nullptr;
static LayerPropSetContainsFn  g_orig_layer_propset_contains = nullptr;
static LayerPropSetCollectFn   g_orig_layer_propset_collect  = nullptr;
static StylusInputUncapper   g_stylus_uncapper;
static WintabSmoothMotionBridge g_wt_motion_bridge;
static WintabProximityGuard  g_wt_prox_guard;
static RulerTickBloatGuard   g_ruler_tick_guard;
static TopChromeBBoxGuard    g_chrome_strip_guard;
static TimelinePanelBBoxGuard g_timeline_bbox_guard;
static VBlankDeferredDirtyPacer g_vblank_dirty_pacer;
static LayerPropSetFastLookup   g_layer_propset_fast;

// Engine 72v2 (v3.7.52): D3D11 Hardware GPU Direct Viewport Transform state
using CanvasViewPaintFn    = void(__fastcall*)(void* self, void* canvas_dc, const int32_t* dirty_cli_rect);
using CanvasRulerRebuildFn = void(__fastcall*)(void* self, const void* bg_color, const void* fg_color);
static InlineHookX64            g_canvas_view_paint_hook;
static CanvasViewPaintFn        g_orig_canvas_view_paint = nullptr;
static InlineHookX64            g_canvas_ruler_rebuild_hook;
static CanvasRulerRebuildFn     g_orig_canvas_ruler_rebuild = nullptr;
static std::atomic<uint64_t>    g_canvas_content_gen{1};
static std::atomic<uint64_t>    g_gpu_scene_gen{1};
static std::atomic<uint64_t>    g_gpu_tile_write_seq{1};
static std::atomic<int64_t>     g_gpu_last_emit_frame_bits{0};
static std::atomic<void*>       g_gpu_last_emit_player{nullptr};
static std::atomic<bool>        g_gpu_canvas_write_dirty{false};
static std::atomic<int32_t>     g_in_gpu_vp_cpu_paint_depth{0};
static std::atomic<bool>        g_gpu_vp_cpu_paint_composited{false};
static std::atomic<void*>       g_last_window_backing_off{nullptr};
static std::atomic<void*>       g_main_pw_window{nullptr};
static std::atomic<void*>       g_main_pw_os_window{nullptr};
static std::atomic<HWND>        g_main_pw_hwnd{nullptr};
static std::atomic<uint64_t>    g_gpu_vp_last_bypass_ms{0};
static std::atomic<bool>        g_gpu_vp_need_cpu_settle{false};
static std::atomic<bool>        g_gpu_vp_prev_unsupported{false};
static RECT                     g_gpu_vp_last_clip_rc{};
static std::atomic<bool>        g_gpu_vp_window_off_stale{false};
static RECT                     g_gpu_vp_stale_clip_rc{};
static void*                    g_gpu_vp_stale_win_off = nullptr;
static thread_local bool        tl_gpu_vp_cpu_painted_main = false;
static std::atomic<uint64_t>    g_gpu_vp_calls{0};
static std::atomic<uint64_t>    g_gpu_vp_elig{0};
static std::atomic<uint32_t>    g_gpu_vp_rej_mask{0};
static std::atomic<int32_t>     g_gpu_vp_last_dpi_x1000{0};
static std::atomic<uint64_t>    g_gpu_vp_ov_clrs{0};
static std::atomic<uint64_t>    g_gpu_vp_ov_cmps{0};
static std::atomic<uint64_t>    g_gpu_vp_ov_lns{0};
static std::atomic<uint64_t>    g_gpu_vp_ov_fills{0};
static std::atomic<uint64_t>    g_gpu_vp_ov_miss_lns{0};
static std::atomic<uint64_t>    g_gpu_vp_ruler_skips{0};
// Track overlay offscreens skipped during GPU VP so their first settle ClearRect wipes full bounds (0 stale trails!)
// Bounded 64-entry ring/LRU sets so CSP offscreen cloning (0x143451450) or tab/resize changes never permanently saturate!
static constexpr uint32_t       kGpuVpDirtyOvCap = 64u;
static void*                    g_gpu_vp_dirty_ov_offs[kGpuVpDirtyOvCap]{};
static uint32_t                 g_gpu_vp_dirty_ov_cnt = 0u;
// Bug H: only skip ClearRect on offscreens proven to be RGBA viewport overlays composited onto window_off!
static void*                    g_gpu_vp_known_ov_offs[kGpuVpDirtyOvCap]{};
static uint32_t                 g_gpu_vp_known_ov_cnt = 0u;

static inline bool gpu_vp_ov_list_contains(void* const* arr, uint32_t cnt, void* p) noexcept {
    if (!p) return false;
    for (uint32_t i = 0u; i < cnt; ++i) {
        if (arr[i] == p) return true;
    }
    return false;
}

static inline void gpu_vp_ov_list_add_lru(void** arr, uint32_t& cnt, uint32_t cap, void* p) noexcept {
    if (!p || cap == 0u) return;
    for (uint32_t i = 0u; i < cnt; ++i) {
        if (arr[i] == p) {
            // Move to back (most recently used)
            for (uint32_t j = i; j + 1u < cnt; ++j) arr[j] = arr[j + 1u];
            arr[cnt - 1u] = p;
            return;
        }
    }
    if (cnt < cap) {
        arr[cnt++] = p;
    } else {
        // Evict oldest entry (slot 0) so new cloned/resized guide offscreens are always recognized!
        for (uint32_t j = 0u; j + 1u < cap; ++j) arr[j] = arr[j + 1u];
        arr[cap - 1u] = p;
    }
}
struct GpuVpRulerSlot { void* self = nullptr; uint64_t last_rebuild_ms = 0ULL; bool deferred = false; };
static GpuVpRulerSlot           g_gpu_vp_ruler_slots[4]{};
static thread_local bool        tl_gpu_vp_ruler_rebuilt = false;
static thread_local GpuViewportFrameParams tl_gpu_vp{};
static thread_local uint64_t               tl_gpu_vp_stamp_ms = 0ULL;
static thread_local bool        tl_in_gpu_vp_cpu_frame = false;
static thread_local bool        tl_gpu_vp_unsupported_seen = false;
static thread_local int32_t     tl_gpu_vp_cpu_clip[4]{};
static std::atomic<uint32_t> g_last_wt_dispatch_cpu_us{0};
static std::atomic<uint64_t> g_pacer_last_8002_qpc{0};
static thread_local bool     tl_ui_lmb_dn         = false;
static thread_local bool     tl_ui_mmb_dn         = false;
static thread_local bool     tl_ui_space_dn       = false;
static thread_local bool     tl_ui_ctrl_dn        = false;
static thread_local bool     tl_ui_shift_dn       = false;
static thread_local uint64_t tl_ui_keys_sync_ms   = 0ULL;
static thread_local POINT    tl_ui_cursor_pt      = {0, 0};
static thread_local bool     tl_ui_cursor_valid   = false;
static thread_local bool     tl_in_wt_synth_mm    = false;
static GuideLayerFilterCache g_guide_layer_cache;
static thread_local GuideLayerFilterCache::ActiveScope tl_guide_scope;
static TimelineStopThreadFn  g_orig_timeline_stop_thread = nullptr;
static UxMsDisposeFn         g_orig_ux_ms_dispose        = nullptr;
static void**                g_ux_ms_dispose_slot        = nullptr;
static SpinLockUncondFn      g_orig_spinlock_uncond      = nullptr;
static SpinLockRetryNFn      g_orig_spinlock_retry       = nullptr;
static BrushToolMouseFn      g_orig_brush_mouse_down     = nullptr;
static BrushToolMouseFn      g_orig_brush_mouse_up       = nullptr;
static BrushToolMouseFn      g_orig_brush_mouse_drag     = nullptr;
using BrushUpdateSlPreviewFn  = ShiftLinePressureEngine::UpdateStraightLinePreviewFn;
using ToolMgrUpdateCursorFn   = void(__fastcall*)(void* tool_mgr, void* mouse_event);
static BrushUpdateSlPreviewFn g_orig_brush_update_sl_preview = nullptr;
static ToolMgrUpdateCursorFn  g_orig_tool_mgr_update_cursor  = nullptr;
using BrushDrawStraightLineFn = ShiftLinePressureEngine::DrawStraightLineFn;
using StrokeFinishPointsFn    = ShiftLinePressureEngine::FinishPointsFn;
using ToolCtxIsModActiveFn    = ShiftLinePressureEngine::IsModifierActiveFn;
static BrushDrawStraightLineFn g_orig_brush_draw_straight_line = nullptr;
static StrokeFinishPointsFn    g_orig_stroke_finish_points     = nullptr;
static ToolCtxIsModActiveFn    g_orig_tool_ctx_is_mod_active   = nullptr;
static ToolBarPlaceButtonsFn       g_orig_tb_place_buttons     = nullptr;
static ToolBarModelNotifyChangedFn g_orig_tb_notify_changed    = nullptr;
static ToolBarModelSaveDefaultFn   g_orig_tb_save_default      = nullptr;
static SetParamSLengthFn           g_orig_set_param_slength    = nullptr;
static SetParamSLengthOnVDataFn    g_orig_set_param_slength_vd = nullptr;
static BrushSizeChangeDragFn       g_orig_brush_size_drag      = nullptr;
static ToolOptCtrlDoLayoutFn       g_orig_tool_opt_do_layout   = nullptr;
static VerticalPanelDockEngine::FnBoothOnDropView    g_orig_booth_ondrop       = nullptr;
static VerticalPanelDockEngine::FnBoothExecuteDrop   g_orig_booth_execdrop     = nullptr;
static VerticalPanelDockEngine::FnDockOnChildRemoved g_orig_dock_childrem      = nullptr;
static VerticalPanelDockEngine::FnBoothSetCollapse   g_orig_booth_set_collapse = nullptr;
static SetCursorFn           g_orig_SetCursor            = nullptr;
static TlTrackEffColorFn     g_orig_tl_track_eff_color   = nullptr;
static TlFindTrackByLayerFn  g_orig_tl_find_track        = nullptr;
static TlLayerEffColorFn     g_orig_tl_layer_eff_color   = nullptr;
static TimelineLayoutDrawFn  g_orig_tl_track_clip_draw   = nullptr;
using TlScrollImplFn       = void(__fastcall*)(void* track_list, int32_t new_sx, int32_t new_sy, int32_t flag);
using TlUpdateDirtyFlagsFn = void(__fastcall*)(void* timeline_view, uint32_t mask);
static TlScrollImplFn        g_orig_tl_scroll_impl       = nullptr;
static TlUpdateDirtyFlagsFn  g_orig_tl_update_dirty      = nullptr;
static std::atomic<uint64_t> g_pacer_last_vblank_qpc{0};
static std::atomic<uint64_t> g_e69_post_disp_flushes{0};
static std::atomic<uint64_t> g_e69_drain_skips_total{0};

// Engine 77v2 (v3.7.49, Experimental / Timeline UI Turbo Suite):
// Memoizes PWTimeLineTrack::GetEffectiveLabelColor (0x143797520), which otherwise walks
// all ~2,000 child layers via IsDescendantLayer + 0x142339020 twice per visible folder track
// on EVERY Timeline WM_PAINT (~6-7% of Timeline Pan!). 2048-slot direct-mapped cache
// invalidated immediately on any structural/UI edit + 1000ms safety TTL.
class TlTrackEffectiveColorCache {
public:
    static constexpr size_t kSlots = 2048u;
    struct Entry {
        void*    track = nullptr;
        uint64_t epoch = 0;
        uint64_t ms    = 0;
        uint8_t  found = 0;
        uint8_t  color12[12]{};
    };
    void bump_epoch() noexcept {
        epoch_.fetch_add(1, std::memory_order_release);
    }
    void clear() noexcept {
        bump_epoch();
        for (size_t i = 0; i < kSlots; ++i) entries_[i].track = nullptr;
    }
    void lookup_or_call(TlTrackEffColorFn orig, void* track, uint8_t* out_opt) noexcept {
        if (!track || !out_opt) {
            orig(track, out_opt);
            return;
        }
        const uint64_t ep  = epoch_.load(std::memory_order_acquire);
        const uint64_t now = GetTickCount64();
        const uintptr_t h  = (reinterpret_cast<uintptr_t>(track) >> 4) * 11400714819323198485ULL;
        Entry& e = entries_[static_cast<size_t>(h >> 53) & (kSlots - 1u)];
        if (e.track == track && e.epoch == ep && now >= e.ms && (now - e.ms) < 1000ULL) {
            hits_.fetch_add(1, std::memory_order_relaxed);
            if (e.found) {
                std::memcpy(out_opt + 4, e.color12, 12);
                if (out_opt[0] == 0) out_opt[0] = 1;
            }
            return;
        }
        misses_.fetch_add(1, std::memory_order_relaxed);
        alignas(8) uint8_t tmp[16]{};
        orig(track, tmp);
        e.track = track;
        e.epoch = ep;
        e.ms    = now;
        e.found = tmp[0] ? 1u : 0u;
        if (e.found) {
            std::memcpy(e.color12, tmp + 4, 12);
            std::memcpy(out_opt + 4, e.color12, 12);
            if (out_opt[0] == 0) out_opt[0] = 1;
        }
    }
    uint64_t hits()   const noexcept { return hits_.load(std::memory_order_relaxed); }
    uint64_t misses() const noexcept { return misses_.load(std::memory_order_relaxed); }
private:
    std::atomic<uint64_t> epoch_{1};
    std::atomic<uint64_t> hits_{0};
    std::atomic<uint64_t> misses_{0};
    Entry                 entries_[kSlots]{};
};
static TlTrackEffectiveColorCache g_tl_track_color_cache;

// Engine 78 (v3.7.49, Experimental / Timeline UI Turbo Suite):
// Zero-Atomic Self-Validating O(1) Cache + Zero-Atomic Scan for PWTimeLine::FindTrackByLayer (0x1437B5430).
// Stock 0x1437B5430 linearly scans [tl_mgr+0x50..0x58] with 4 atomic lock inc/cmpxchg/xadd bus locks per
// track on every Timeline draw (~2.0% leaf UI CPU!). We validate a direct-mapped index hint against
// (tl_mgr, target_layer, vector_sig, epoch, beg[idx].ptr, track_weak_layer) -> mathematically zero staleness!
class TlFindTrackByLayerCache {
public:
    static constexpr size_t   kSlots    = 1024u;
    static constexpr uint32_t kNotFound = 0xFFFFFFFFu;
    using HasPropTypeFn = int32_t(__fastcall*)(const void* layer, int32_t prop_id);
    using SpDtorFn      = void(__fastcall*)(void* sp);

    struct Entry {
        void*     tl_mgr    = nullptr;
        void*     layer     = nullptr;
        void*     track_ptr = nullptr;
        uintptr_t vec_sig   = 0;
        uint64_t  epoch     = 0;
        uint32_t  idx       = kNotFound;
    };

    void bump_epoch() noexcept {
        epoch_.fetch_add(1, std::memory_order_release);
    }
    void clear() noexcept {
        bump_epoch();
        for (size_t i = 0; i < kSlots; ++i) entries_[i].tl_mgr = nullptr;
    }

    static inline void* read_track_layer_raw(const void* tr_v) noexcept {
        const auto* tr = reinterpret_cast<const uint8_t*>(tr_v);
        const auto* ctrl = *reinterpret_cast<const int32_t* const*>(tr + 0x110);
        return (ctrl && ctrl[2] > 0) ? *reinterpret_cast<void* const*>(tr + 0x108) : nullptr;
    }

    BoostSharedPtr* find_or_call(
        TlFindTrackByLayerFn orig,
        HasPropTypeFn        fn_has_prop,
        SpDtorFn             fn_sp_dtor,
        void*                tl_mgr,
        BoostSharedPtr*      out_track,
        BoostSharedPtr*      layer_sp
    ) noexcept {
        if (!tl_mgr || !out_track || !layer_sp || !fn_has_prop || !fn_sp_dtor) {
            return orig(tl_mgr, out_track, layer_sp);
        }
        const auto* p   = reinterpret_cast<const uint8_t*>(tl_mgr);
        const auto* beg = *reinterpret_cast<const BoostSharedPtr* const*>(p + 0x50);
        const auto* end = *reinterpret_cast<const BoostSharedPtr* const*>(p + 0x58);
        if (!beg || end < beg) {
            return orig(tl_mgr, out_track, layer_sp);
        }
        const ptrdiff_t count = end - beg;
        if (count <= 0) {
            out_track->ptr  = nullptr;
            out_track->ctrl = nullptr;
            fn_sp_dtor(layer_sp);
            return out_track;
        }
        if (count >= 65536) {
            return orig(tl_mgr, out_track, layer_sp);
        }

        void* const target_layer = layer_sp->ptr;
        const uintptr_t vec_sig  = reinterpret_cast<uintptr_t>(beg) ^ (reinterpret_cast<uintptr_t>(end) << 1);
        const uint64_t  ep       = epoch_.load(std::memory_order_acquire);
        const uintptr_t h = (reinterpret_cast<uintptr_t>(tl_mgr) ^
                             (reinterpret_cast<uintptr_t>(target_layer) * 11400714819323198485ULL)) *
                            0x9E3779B97F4A7C15ULL;
        Entry& e = entries_[static_cast<size_t>(h >> 54) & (kSlots - 1u)];

        if (e.tl_mgr == tl_mgr && e.layer == target_layer && e.vec_sig == vec_sig && e.epoch == ep) {
            if (e.idx == kNotFound) {
                hits_.fetch_add(1, std::memory_order_relaxed);
                out_track->ptr  = nullptr;
                out_track->ctrl = nullptr;
                fn_sp_dtor(layer_sp);
                return out_track;
            }
            if (static_cast<ptrdiff_t>(e.idx) < count) {
                const BoostSharedPtr& cand = beg[e.idx];
                if (cand.ptr && cand.ptr == e.track_ptr && read_track_layer_raw(cand.ptr) == target_layer) {
                    hits_.fetch_add(1, std::memory_order_relaxed);
                    out_track->ptr  = cand.ptr;
                    out_track->ctrl = cand.ctrl;
                    if (out_track->ctrl) {
                        InterlockedIncrement(reinterpret_cast<volatile LONG*>(out_track->ctrl + 0x08));
                    }
                    fn_sp_dtor(layer_sp);
                    return out_track;
                }
            }
        }

        misses_.fetch_add(1, std::memory_order_relaxed);
        int32_t prop_state = -1; // lazily evaluated only on first pointer match
        uint32_t found_idx = kNotFound;
        void*    found_ptr = nullptr;
        for (ptrdiff_t i = 0; i < count; ++i) {
            void* tr = beg[i].ptr;
            if (!tr) continue;
            if (read_track_layer_raw(tr) != target_layer) continue;
            if (prop_state < 0) {
                prop_state = target_layer ? fn_has_prop(target_layer, 0x191) : 0;
            }
            if (prop_state == 0 || *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(tr) + 0x60) == 0xBB8) {
                found_idx = static_cast<uint32_t>(i);
                found_ptr = tr;
                break;
            }
        }

        e.tl_mgr    = tl_mgr;
        e.layer     = target_layer;
        e.track_ptr = found_ptr;
        e.vec_sig   = vec_sig;
        e.epoch     = ep;
        e.idx       = found_idx;

        if (found_idx != kNotFound) {
            const BoostSharedPtr& hit = beg[found_idx];
            out_track->ptr  = hit.ptr;
            out_track->ctrl = hit.ctrl;
            if (out_track->ctrl) {
                InterlockedIncrement(reinterpret_cast<volatile LONG*>(out_track->ctrl + 0x08));
            }
        } else {
            out_track->ptr  = nullptr;
            out_track->ctrl = nullptr;
        }
        fn_sp_dtor(layer_sp);
        return out_track;
    }

    uint64_t hits()   const noexcept { return hits_.load(std::memory_order_relaxed); }
    uint64_t misses() const noexcept { return misses_.load(std::memory_order_relaxed); }

private:
    std::atomic<uint64_t> epoch_{1};
    std::atomic<uint64_t> hits_{0};
    std::atomic<uint64_t> misses_{0};
    Entry                 entries_[kSlots]{};
};
static TlFindTrackByLayerCache g_tl_find_track_cache;

// Engine 79 (v3.7.50, Experimental / Timeline UI Turbo Suite):
// Memoizes PWTimeLine::GetLayerEffectiveLabelColor (0x143028CC0), sister to Engine 77,
// which walks all ~2,000 child layers via 0x1424325B0 + IsDescendantLayer during Timeline
// track drawing (~2.5% leaf CPU). Consumes layer_sp by value (releases via SharedPtr::Dtor).
class TlLayerEffectiveColorCache {
public:
    static constexpr size_t kSlots = 2048u;
    using SpDtorFn = void(__fastcall*)(void* sp);

    struct Entry {
        void*    layer = nullptr;
        uint64_t epoch = 0;
        uint64_t ms    = 0;
        uint8_t  opt16[16]{};
    };

    void bump_epoch() noexcept {
        epoch_.fetch_add(1, std::memory_order_release);
    }
    void clear() noexcept {
        bump_epoch();
        for (size_t i = 0; i < kSlots; ++i) entries_[i].layer = nullptr;
    }

    uint8_t* lookup_or_call(
        TlLayerEffColorFn orig,
        SpDtorFn          fn_sp_dtor,
        uint8_t*          out_opt,
        BoostSharedPtr*   layer_sp
    ) noexcept {
        if (!out_opt || !layer_sp || !fn_sp_dtor) {
            return orig(out_opt, layer_sp);
        }
        void* const lp = layer_sp->ptr;
        if (!lp) {
            out_opt[0] = 0;
            fn_sp_dtor(layer_sp);
            return out_opt;
        }
        const uint64_t ep  = epoch_.load(std::memory_order_acquire);
        const uint64_t now = GetTickCount64();
        const uintptr_t h  = (reinterpret_cast<uintptr_t>(lp) >> 4) * 11400714819323198485ULL;
        Entry& e = entries_[static_cast<size_t>(h >> 53) & (kSlots - 1u)];
        if (e.layer == lp && e.epoch == ep && now >= e.ms && (now - e.ms) < 1000ULL) {
            hits_.fetch_add(1, std::memory_order_relaxed);
            std::memcpy(out_opt, e.opt16, 16);
            fn_sp_dtor(layer_sp);
            return out_opt;
        }
        misses_.fetch_add(1, std::memory_order_relaxed);
        uint8_t* ret = orig(out_opt, layer_sp);
        e.layer = lp;
        e.epoch = ep;
        e.ms    = now;
        std::memcpy(e.opt16, out_opt, 16);
        return ret;
    }

    uint64_t hits()   const noexcept { return hits_.load(std::memory_order_relaxed); }
    uint64_t misses() const noexcept { return misses_.load(std::memory_order_relaxed); }
private:
    std::atomic<uint64_t> epoch_{1};
    std::atomic<uint64_t> hits_{0};
    std::atomic<uint64_t> misses_{0};
    Entry                 entries_[kSlots]{};
};
static TlLayerEffectiveColorCache g_tl_layer_color_cache;

// Engine 80 (v3.7.51, Experimental / Timeline UI Turbo Suite):
// Overscan Scroll Cache for PWTrackClipView::Draw (0x1432B1F10) and PWTimeControllBarView::Draw (0x14302B820).
// Stock CSP destroys & rebuilds ~10 separate 2574x363 offscreens on EVERY single timeline scroll pixel
// (~7-8ms/frame, 12 GB/s slab zeroing). During continuous scroll (scroll_streak >= 2, drag_mode == 0,
// playback/scrub inactive), Engine 80 builds ONE direction-biased overscan offscreen (~1.4x wider) via
// native Draw() and serves the next ~80-120 scroll frames via a 0.08ms 7-core AVX2 crop into the view's
// cached offscreen slot (+0x3A8 / +0x318), letting CSP jump straight to its native 0.15ms blit path!
class TimelineOverscanScrollCache {
public:
    using CreateOffFn = BoostSharedPtr*(__fastcall*)(BoostSharedPtr* out_sp);
    using InitRgbaFn  = void(__fastcall*)(void* off, int32_t w, int32_t h, int32_t bpc);
    using GetDimFn    = int32_t(__fastcall*)(const void* off);
    using SpDtorFn    = void(__fastcall*)(BoostSharedPtr* sp);
    using DrawViewFn  = void(__fastcall*)(void* view, void* gc);

    struct ViewSpec {
        uint32_t off_reader    = 0x248u;
        uint32_t off_fw        = 0x268u;
        uint32_t off_sx        = 0x270u;
        uint32_t off_sy        = 0x274u;
        uint32_t off_drag_mode = 0x278u;
        uint32_t off_slot      = 0x3A8u;
        bool     allow_y       = true;
        bool     is_ruler      = false;
    };

    void init_helpers(CreateOffFn c, InitRgbaFn i, GetDimFn gw, GetDimFn gh, SpDtorFn d) noexcept {
        fn_create_    = c;
        fn_init_rgba_ = i;
        fn_get_w_     = gw;
        fn_get_h_     = gh;
        fn_sp_dtor_   = d;
    }

    void bump_epoch() noexcept {
        epoch_.fetch_add(1, std::memory_order_release);
    }

    void release_all() noexcept {
        bump_epoch();
        release_slot(track_st_);
        release_slot(ruler_st_);
    }

    template <typename PoolT>
    bool try_draw(
        DrawViewFn                  orig,
        void*                       view,
        void*                       gc,
        const ViewSpec&             spec,
        PWOffCopyRectSimpleFn       copy_orig,
        const CanvasMtTurboEngine&  canvas_mt,
        PoolT&                      pool,
        uint32_t                    max_threads,
        TurboStats&                 stats
    ) noexcept {
        if (!orig || !view || !gc || !copy_orig ||
            !fn_create_ || !fn_init_rgba_ || !fn_get_w_ || !fn_get_h_ || !fn_sp_dtor_) {
            return false;
        }
        if (reentrant_) return false;
        SlotState& st = spec.is_ruler ? ruler_st_ : track_st_;
        if (st.dpi_mismatch) return false;

        auto* vb = reinterpret_cast<uint8_t*>(view);
        auto* rc = reinterpret_cast<int32_t*>(vb + 0xB0u);
        const int32_t W = rc[2] - rc[0];
        const int32_t H = rc[3] - rc[1];
        if (W <= 0 || H <= 0 || W > 4096 || H > 2048) {
            release_slot(st);
            return false;
        }
        void* const reader = *reinterpret_cast<void* const*>(vb + spec.off_reader);
        if (!reader) {
            release_slot(st);
            return false;
        }
        const double fw = *reinterpret_cast<const double*>(vb + spec.off_fw);
        auto* p_sx = reinterpret_cast<int32_t*>(vb + spec.off_sx);
        auto* p_sy = spec.allow_y ? reinterpret_cast<int32_t*>(vb + spec.off_sy) : nullptr;
        const int32_t sx = *p_sx;
        const int32_t sy = p_sy ? *p_sy : 0;
        const int32_t drag_mode = (spec.off_drag_mode != 0u)
            ? *reinterpret_cast<const int32_t*>(vb + spec.off_drag_mode) : 0;
        auto* slot = reinterpret_cast<BoostSharedPtr*>(vb + spec.off_slot);
        const uint64_t now_ms = GetTickCount64();
        const uint64_t cur_ep = epoch_.load(std::memory_order_acquire);

        if (sx < -512 || sy < -512 || !(fw > 0.0) || drag_mode != 0) {
            if (!spec.is_ruler) {
                if (drag_mode != 0) {
                    sk_dm_.fetch_add(1, std::memory_order_relaxed);
                    last_dm_.store(drag_mode, std::memory_order_relaxed);
                } else {
                    sk_neg_.fetch_add(1, std::memory_order_relaxed);
                    last_neg_sx_.store(sx, std::memory_order_relaxed);
                    last_neg_sy_.store(sy, std::memory_order_relaxed);
                }
            }
            release_slot(st);
            st.scroll_streak = 0;
            return false;
        }
        if (slot->ptr != nullptr) {
            // CSP already has a cached offscreen for this view — let native 0.15ms blit run!
            if (!spec.is_ruler) sk_slot_.fetch_add(1, std::memory_order_relaxed);
            if (st.epoch != cur_ep || (st.overscan_off.ptr && now_ms > st.last_ms && (now_ms - st.last_ms) > 1000ULL)) {
                release_slot(st);
            }
            st.view        = view;
            st.reader      = reader;
            st.frame_width = fw;
            st.view_w      = W;
            st.view_h      = H;
            st.epoch       = cur_ep;
            st.last_sx     = sx;
            st.last_sy     = sy;
            st.last_ms     = now_ms;
            return false;
        }

        // slot->ptr == nullptr: CSP invalidated its offscreen!
        if (st.view == view && sx == st.last_sx && sy == st.last_sy) {
            // Non-scroll invalidation (edit / selection / theme / frame change) -> invalidate immediately!
            if (!spec.is_ruler) sk_same_.fetch_add(1, std::memory_order_relaxed);
            release_slot(st);
            st.scroll_streak = 0;
            st.reader        = reader;
            st.frame_width   = fw;
            st.view_w        = W;
            st.view_h        = H;
            st.epoch         = cur_ep;
            st.last_ms       = now_ms;
            return false;
        }

        const bool same_ctx =
            (st.view == view && st.reader == reader && st.frame_width == fw &&
             st.view_w == W && st.view_h == H && st.epoch == cur_ep &&
             now_ms >= st.last_ms && (now_ms - st.last_ms) <= 1000ULL);
        if (!same_ctx) {
            if (!spec.is_ruler) sk_ctx_.fetch_add(1, std::memory_order_relaxed);
            release_slot(st);
            st.view          = view;
            st.reader        = reader;
            st.frame_width   = fw;
            st.view_w        = W;
            st.view_h        = H;
            st.epoch         = cur_ep;
            st.last_sx       = sx;
            st.last_sy       = sy;
            st.last_ms       = now_ms;
            st.scroll_streak = 1;
            return false;
        }

        ++st.scroll_streak;

        // 1) Fast overscan HIT path (~0.08ms 7-core AVX2 crop + ~0.15ms native blit!)
        if (st.overscan_off.ptr != nullptr &&
            sx >= st.base_sx && (sx + W) <= (st.base_sx + st.ov_w) &&
            sy >= st.base_sy && (sy + H) <= (st.base_sy + st.ov_h)) {
            if (ensure_view_off(st, W, H)) {
                canvas_mt.copy_rect_simple_mt(
                    copy_orig, st.view_off.ptr, 0, 0, W, H,
                    st.overscan_off.ptr, sx - st.base_sx, sy - st.base_sy, 0u,
                    pool, max_threads, stats, false);
                assign_retained_to_slot(slot, st.view_off);
                st.last_sx = sx;
                st.last_sy = sy;
                st.last_ms = now_ms;
                if (spec.is_ruler) ruler_hits_.fetch_add(1, std::memory_order_relaxed);
                else               track_hits_.fetch_add(1, std::memory_order_relaxed);
                reentrant_ = true;
                orig(view, gc);
                reentrant_ = false;
                return true;
            }
        }

        // 2) Continuous scroll rebuild path (scroll_streak >= 2): build ONE direction-biased overscan buffer
        if (st.scroll_streak < 2) {
            st.last_sx = sx;
            st.last_sy = sy;
            st.last_ms = now_ms;
            return false;
        }

        // v3.8.7: Axis-selective overscan padding so pure horizontal Timeline pans never
        // waste +70% height rendering offscreen vertical rows, and pure vertical scrolls never
        // waste +40% width rendering offscreen frames (2x faster overscan rebuilds!).
        const int32_t dsx = sx - st.last_sx;
        const int32_t dsy = spec.allow_y ? (sy - st.last_sy) : 0;
        const int32_t want_l = (dsx != 0) ? ((dsx < 0) ? 1024 : 256) : 0;
        const int32_t pad_l  = std::min<int32_t>(want_l, std::max<int32_t>(0, sx));
        const int32_t pad_r  = (dsx != 0) ? ((dsx > 0) ? 1024 : 256) : 0;
        const int32_t want_t = (spec.allow_y && dsy != 0) ? ((dsy < 0) ? 256 : 64) : 0;
        const int32_t pad_t  = (spec.allow_y && dsy != 0) ? std::min<int32_t>(want_t, std::max<int32_t>(0, sy)) : 0;
        const int32_t pad_b  = (spec.allow_y && dsy != 0) ? ((dsy > 0) ? 256 : 64) : 0;
        const int32_t ov_w = W + pad_l + pad_r;
        const int32_t ov_h = H + pad_t + pad_b;
        if (ov_w > 8192 || ov_h > 4096 || (pad_l == 0 && pad_r == 0 && pad_t == 0 && pad_b == 0)) {
            st.last_sx = sx;
            st.last_sy = sy;
            st.last_ms = now_ms;
            return false;
        }

        reentrant_ = true;
        run_inflated_orig_seh(
            orig, view, gc, rc, p_sx, p_sy,
            rc[0] + ov_w, rc[1] + ov_h, sx - pad_l, spec.allow_y ? (sy - pad_t) : 0);
        reentrant_ = false;

        if (!slot->ptr || !slot->ctrl) {
            st.last_sx = sx;
            st.last_sy = sy;
            st.last_ms = now_ms;
            return true;
        }
        const int32_t built_w = fn_get_w_(slot->ptr);
        const int32_t built_h = fn_get_h_(slot->ptr);
        if (built_w != ov_w || built_h != ov_h) {
            // Non-1.0 DPI scaling detected: disable safely and re-render exact native frame once!
            release_sp(*slot);
            release_slot(st);
            st.dpi_mismatch = true;
            reentrant_ = true;
            orig(view, gc);
            reentrant_ = false;
            return true;
        }

        // Move built overscan offscreen out of *slot into st.overscan_off
        release_sp(st.overscan_off);
        st.overscan_off = *slot;
        slot->ptr  = nullptr;
        slot->ctrl = nullptr;
        st.base_sx = sx - pad_l;
        st.base_sy = sy - pad_t;
        st.ov_w    = ov_w;
        st.ov_h    = ov_h;
        st.last_sx = sx;
        st.last_sy = sy;
        st.last_ms = now_ms;
        rebuilds_.fetch_add(1, std::memory_order_relaxed);

        if (ensure_view_off(st, W, H)) {
            canvas_mt.copy_rect_simple_mt(
                copy_orig, st.view_off.ptr, 0, 0, W, H,
                st.overscan_off.ptr, pad_l, pad_t, 0u,
                pool, max_threads, stats, false);
            assign_retained_to_slot(slot, st.view_off);
            reentrant_ = true;
            orig(view, gc);
            reentrant_ = false;
            return true;
        }

        release_slot(st);
        reentrant_ = true;
        orig(view, gc);
        reentrant_ = false;
        return true;
    }

    uint64_t track_hits() const noexcept { return track_hits_.load(std::memory_order_relaxed); }
    uint64_t ruler_hits() const noexcept { return ruler_hits_.load(std::memory_order_relaxed); }
    uint64_t rebuilds()   const noexcept { return rebuilds_.load(std::memory_order_relaxed); }
    uint64_t sk_neg()     const noexcept { return sk_neg_.load(std::memory_order_relaxed); }
    uint64_t sk_dm()      const noexcept { return sk_dm_.load(std::memory_order_relaxed); }
    uint64_t sk_slot()    const noexcept { return sk_slot_.load(std::memory_order_relaxed); }
    uint64_t sk_same()    const noexcept { return sk_same_.load(std::memory_order_relaxed); }
    uint64_t sk_ctx()     const noexcept { return sk_ctx_.load(std::memory_order_relaxed); }
    int32_t  last_neg_sx() const noexcept { return last_neg_sx_.load(std::memory_order_relaxed); }
    int32_t  last_neg_sy() const noexcept { return last_neg_sy_.load(std::memory_order_relaxed); }
    int32_t  last_dm()     const noexcept { return last_dm_.load(std::memory_order_relaxed); }

private:
    struct SlotState {
        void*          view          = nullptr;
        void*          reader        = nullptr;
        double         frame_width   = 0.0;
        int32_t        view_w        = 0;
        int32_t        view_h        = 0;
        int32_t        base_sx       = 0;
        int32_t        base_sy       = 0;
        int32_t        ov_w          = 0;
        int32_t        ov_h          = 0;
        int32_t        last_sx       = -1;
        int32_t        last_sy       = -1;
        uint64_t       epoch         = 0;
        uint64_t       last_ms       = 0;
        uint32_t       scroll_streak = 0;
        bool           dpi_mismatch  = false;
        BoostSharedPtr overscan_off{};
        BoostSharedPtr view_off{};
    };

    static void run_inflated_orig_seh(
        DrawViewFn orig, void* view, void* gc,
        int32_t* rc, int32_t* p_sx, int32_t* p_sy,
        int32_t new_rc2, int32_t new_rc3, int32_t new_sx, int32_t new_sy
    ) noexcept {
        const int32_t old_rc2 = rc[2];
        const int32_t old_rc3 = rc[3];
        const int32_t old_sx  = *p_sx;
        const int32_t old_sy  = p_sy ? *p_sy : 0;
        rc[2] = new_rc2;
        rc[3] = new_rc3;
        *p_sx = new_sx;
        if (p_sy) *p_sy = new_sy;
        __try {
            orig(view, gc);
        } __finally {
            rc[2] = old_rc2;
            rc[3] = old_rc3;
            *p_sx = old_sx;
            if (p_sy) *p_sy = old_sy;
        }
    }

    void release_sp(BoostSharedPtr& sp) noexcept {
        if (sp.ctrl && fn_sp_dtor_) {
            BoostSharedPtr tmp = sp;
            sp.ptr  = nullptr;
            sp.ctrl = nullptr;
            fn_sp_dtor_(&tmp);
        } else {
            sp.ptr  = nullptr;
            sp.ctrl = nullptr;
        }
    }

    void release_slot(SlotState& st) noexcept {
        release_sp(st.overscan_off);
        release_sp(st.view_off);
        st.ov_w = 0;
        st.ov_h = 0;
    }

    void assign_retained_to_slot(BoostSharedPtr* slot, const BoostSharedPtr& src) noexcept {
        if (slot->ptr == src.ptr && slot->ctrl == src.ctrl) return;
        if (src.ctrl) _InterlockedIncrement(reinterpret_cast<volatile LONG*>(src.ctrl + 8));
        BoostSharedPtr old = *slot;
        slot->ptr  = src.ptr;
        slot->ctrl = src.ctrl;
        if (old.ctrl && fn_sp_dtor_) fn_sp_dtor_(&old);
    }

    bool ensure_view_off(SlotState& st, int32_t w, int32_t h) noexcept {
        if (st.view_off.ptr && st.view_off.ctrl) {
            const int32_t use_cnt = *reinterpret_cast<const volatile LONG*>(st.view_off.ctrl + 8);
            if (use_cnt == 1 && fn_get_w_(st.view_off.ptr) == w && fn_get_h_(st.view_off.ptr) == h) {
                return true;
            }
            release_sp(st.view_off);
        }
        BoostSharedPtr fresh{};
        fn_create_(&fresh);
        if (!fresh.ptr || !fresh.ctrl) {
            release_sp(fresh);
            return false;
        }
        fn_init_rgba_(fresh.ptr, w, h, 1);
        st.view_off = fresh;
        return true;
    }

    CreateOffFn           fn_create_    = nullptr;
    InitRgbaFn            fn_init_rgba_ = nullptr;
    GetDimFn              fn_get_w_     = nullptr;
    GetDimFn              fn_get_h_     = nullptr;
    SpDtorFn              fn_sp_dtor_   = nullptr;
    bool                  reentrant_    = false;
    SlotState             track_st_{};
    SlotState             ruler_st_{};
    std::atomic<uint64_t> epoch_{1};
    std::atomic<uint64_t> track_hits_{0};
    std::atomic<uint64_t> ruler_hits_{0};
    std::atomic<uint64_t> rebuilds_{0};
    std::atomic<uint64_t> sk_neg_{0};
    std::atomic<uint64_t> sk_dm_{0};
    std::atomic<uint64_t> sk_slot_{0};
    std::atomic<uint64_t> sk_same_{0};
    std::atomic<uint64_t> sk_ctx_{0};
    std::atomic<int32_t>  last_neg_sx_{0};
    std::atomic<int32_t>  last_neg_sy_{0};
    std::atomic<int32_t>  last_dm_{0};
};
static TimelineOverscanScrollCache g_tl_scroll_cache;

static void boost_csp_process_priority_if_normal() noexcept {
    HANDLE proc = GetCurrentProcess();
    if (GetPriorityClass(proc) == NORMAL_PRIORITY_CLASS) {
        SetPriorityClass(proc, ABOVE_NORMAL_PRIORITY_CLASS);
    }
}
// v3.7.3 Wave B hooks & engine instances (Experimental Tab)
using BrushMergeAlpha15to8Fn = void(__fastcall*)(void* stroke, BoostSharedPtr* dst_off_sp_byval, const int32_t* rect);
using MipmapDownsample8bitFn = void(__fastcall*)(void* dst_acc, void* src_acc, int32_t dst_w, int32_t dst_h, int32_t shift);
using TlInvalidatePlayheadFn = void(__fastcall*)(void* panel, int32_t update_flag);
using ModifierLookupActionsFn     = void(__fastcall*)(void* table, BoostSharedPtr* vdata_byval, uint32_t modifier_mask, void* ctx_vec, void* out_actions);
using ModifierLookupShiftActionFn = int32_t(__fastcall*)(void* table, BoostSharedPtr* vdata_byval, uint32_t modifier_mask);
using ModifierResolveToolShiftFn  = BoostSharedPtr*(__fastcall*)(void* table, BoostSharedPtr* out_sp, BoostSharedPtr* vdata_byval, uint32_t modifier_mask, BoostSharedPtr* variant_mgr_byval, int32_t* out_mode, int32_t* out_flag);
static InlineHookX64                     g_flood_fill_hook;
static InlineHookX64                     g_fill_commit_hook;
static InlineHookX64                     g_mod_lookup_actions_hook;
static InlineHookX64                     g_mod_lookup_shift_action_hook;
static InlineHookX64                     g_mod_resolve_tool_shift_hook;
static InlineHookX64                     g_brush_merge_hook;
static InlineHookX64                     g_mipmap_ds_hook;
static InlineHookX64                     g_tl_inv_playhead_hook;
static InlineHookX64                     g_icc_trc_hook;
static InlineHookX64                     g_tl_cel_label_hook;
static InlineHookX64                     g_vp_bilinear_scanline_hook;
static InlineHookX64                     g_viewport_nearest_live_hook;
static InlineHookX64                     g_vp_areabox_scanline_hook;
static InlineHookX64                     g_vp_areabox_downscale_hook;
static FloodFillExecuteFn                g_orig_flood_fill               = nullptr;
static FillCommitFn                      g_orig_fill_commit              = nullptr;
static ModifierLookupActionsFn           g_orig_modifier_lookup_actions  = nullptr;
static ModifierLookupShiftActionFn       g_orig_modifier_lookup_shift_action = nullptr;
static ModifierResolveToolShiftFn        g_orig_modifier_resolve_tool_shift  = nullptr;
static CspToolVdataResolver              g_tool_vdata_resolver;
static std::atomic<void*>                g_modkey_tool_mgr{nullptr};
static std::atomic<uint64_t>             g_modkey_brush_snap_rewrites{0u};
static std::atomic<uint64_t>             g_modkey_fill_qu_rewrites{0u};
static std::atomic<uint64_t>             g_modkey_fill_sess_rewrites{0u};
static BrushMergeAlpha15to8Fn            g_orig_brush_merge              = nullptr;
static WindowsInkDeviceCache::GetPtrRectsFn g_orig_GetPointerDeviceRects = nullptr;
static WindowsInkDeviceCache::GetPtrPropsFn g_orig_GetPointerDeviceProps = nullptr;
static MipmapDownsample8bitFn            g_orig_mipmap_ds                = nullptr;
static TlInvalidatePlayheadFn            g_orig_tl_inv_playhead          = nullptr;
static IccTrcCacheTurbo::CurveApplyFn    g_orig_icc_trc                  = nullptr;
static DrawTimelineCelLabelFn            g_orig_draw_tl_cel_label        = nullptr;
static ViewportBilinearResampleFn        g_orig_vp_bilinear_scanline     = nullptr;
static ViewportNearestFn                 g_orig_viewport_nearest_live    = nullptr;
static ViewportBilinearResampleFn        g_orig_vp_areabox_scanline      = nullptr;
static ViewportBilinearResampleFn        g_orig_vp_areabox_downscale     = nullptr;
static CspSmartFillBridge                g_smart_fill;
static BrushMergeAlphaTurbo              g_brush_merge_turbo;
static WindowsInkDeviceCache             g_win_ink_cache;
static MipmapDownsampleTurbo             g_mipmap_turbo;
static TimelineUiTurbo                   g_tl_ui_turbo;
static IccTrcCacheTurbo                  g_icc_trc_turbo;
static TimelineCelLabelCacheEngine       g_cel_label_cache;
static TurboViewportBilinearScanlineAVX2 g_vp_bilinear_scanline;
static TurboViewportAreaBoxScanlineAVX2  g_vp_areabox_scanline;
static TurboViewportAreaBoxDownscaleAVX2 g_vp_areabox_downscale;
static std::atomic<uint64_t>             g_vp_nearest_live_calls{0};
static std::atomic<uint64_t>             g_wave_b_last_flush_ms{0};
static std::atomic<bool>                 g_wave_b_async_busy{false};
static std::atomic<bool>                 g_wave_b_deactivated{false};
static void flush_wave_b_stats_log(bool force) noexcept;
static std::atomic<uint64_t> g_last_canvas_blit_qpc{0};
static std::atomic<uint64_t> g_win_prop_gen{1};
static std::atomic<uint64_t> g_win_capture_gen{1};
// v3.7.6: Per-generation exact-count burst-warm physical-core canvas pool + foreground 1ms timer + live frame-pacing telemetry (0 Gen-0 ABI impact!)
static FastCanvasPool        g_fast_canvas_pool;
static FastCanvasPool        g_resample_pool;
static GpuBicubicResampleEngine g_gpu_bicubic;
static GpuPlaybackController    g_gpu_playback;
static thread_local bool        tl_gp_expect_settle_blit = false;
static std::atomic<bool>        g_cold_bench_reset_gp_vram{false};
static E82ScrubBurstDetector    g_gpu_scrub_burst{};
static std::atomic<uint64_t>    g_gpu_last_wheel_zoom_ms{0ULL};
static std::atomic<uint64_t>    g_gpu_last_pan_zoom_ms{0ULL};
static std::atomic<uint64_t>    g_gpu_vp_xform_active_until_ms{0ULL};
static std::atomic<uint64_t>    g_gpu_last_brush_write_ms{0ULL};
static std::atomic<uint64_t>    g_pacer_mon_refresh_ms{0ULL};
static std::atomic<bool>        g_e82_ext_limiter_warned{false};
static std::atomic<bool>     g_fg_1ms_timer_active{false};
static std::atomic<uint64_t> g_fg_1ms_last_check_ms{0};
static std::atomic<uint64_t> g_canvas_blit_count{0};
static std::atomic<uint64_t> g_canvas_blit_total_us{0};
static std::atomic<uint64_t> g_canvas_blit_active_intervals{0};
static std::atomic<uint64_t> g_canvas_blit_interval_us_sum{0};
static std::atomic<uint64_t> g_canvas_blit_nonpb_intervals{0};
static std::atomic<uint64_t> g_canvas_blit_nonpb_us_sum{0};
static std::atomic<uint64_t> g_canvas_blit_prev_end_qpc{0};
static std::atomic<int32_t>  g_canvas_last_blit_w{0};
static std::atomic<int32_t>  g_canvas_last_blit_h{0};
static std::atomic<uintptr_t> g_canvas_last_blit_hwnd{0};
// v3.7.33: Split live A/B canvas pacing telemetry (idx 0 = Stock CSP OFF, idx 1 = CSP-Turbo ON)
static std::atomic<uint64_t> g_ab_blit_count[2]{};
static std::atomic<uint64_t> g_ab_blit_total_us[2]{};
static std::atomic<uint64_t> g_ab_nonpb_intervals[2]{};
static std::atomic<uint64_t> g_ab_nonpb_us_sum[2]{};
static std::atomic<uint64_t> g_ab_prev_end_qpc{0};
static std::atomic<int32_t>  g_ab_prev_live{-1};
// v3.8.6: Apples-to-apples size-bucketed A/B telemetry (eliminates Simpson's Paradox!)
// Bucket 0 = small brush (<262k px), 1 = med (262k..1.5M px), 2 = full viewport (>=1.5M px)
static std::atomic<uint64_t> g_ab_bkt_cnt[2][3]{};
static std::atomic<uint64_t> g_ab_bkt_rend_us[2][3]{};
static std::atomic<uint64_t> g_ab_bkt_blit_us[2][3]{};
static std::atomic<int32_t>  g_last_canvas_vp_rc[4]{};
// v3.7.34: Engine 69 (120+ FPS Viewport Paint Pacer) + FPS percentile ring + blit size split + non-playback PWTimer buckets
static std::atomic<uint32_t> g_canvas_blit_tid{0};
static std::atomic<bool>     g_pacer_dirty_pending{false};
static std::atomic<uint64_t> g_pacer_last_paint_start_qpc{0};
static std::atomic<uint64_t> g_pacer_last_paint_end_qpc{0};
static std::atomic<uint32_t> g_pacer_cached_mon_hz{165u};
static std::atomic<uint64_t> g_e69_dirty_marks{0};
static std::atomic<uint64_t> g_e69_flushes{0};
static std::atomic<uint64_t> g_e69_flush_us_sum{0};
static std::atomic<uint64_t> g_e69_skipped_not_dirty{0};
static std::atomic<uint64_t> g_e69_msg_mouse{0};
static std::atomic<uint64_t> g_e69_msg_800c{0};
static std::atomic<uint64_t> g_e69_msg_wintab{0};
static std::atomic<uint64_t> g_e69_msg_ptr{0};
static std::atomic<uint64_t> g_e69_msg_timer{0};
static std::atomic<uint64_t> g_e69_msg_other{0};
static std::atomic<uint32_t> g_e69_last_other_msg{0};
// v3.7.35: Exact 4-stage microsecond frame breakdown (idle -> queue_wait -> wm_paint_render -> screen_blit)
static std::atomic<uint64_t> g_pacer_first_dirty_qpc{0};
static std::atomic<uint64_t> g_pacer_wmpaint_entry_qpc{0};
static std::atomic<uint64_t> g_stage_samples{0};
static std::atomic<uint64_t> g_stage_idle_us_sum{0};
static std::atomic<uint64_t> g_stage_wait_us_sum{0};
static std::atomic<uint64_t> g_stage_render_us_sum{0};
static std::atomic<uint64_t> g_stage_blit_us_sum{0};
static std::atomic<uint64_t> g_full_stage_samples{0};
static std::atomic<uint64_t> g_full_stage_idle_us_sum{0};
static std::atomic<uint64_t> g_full_stage_wait_us_sum{0};
static std::atomic<uint64_t> g_full_stage_render_us_sum{0};
static std::atomic<uint64_t> g_full_stage_blit_us_sum{0};
static constexpr uint32_t    kNonPbRingSize = 128u;
static std::atomic<uint32_t> g_nonpb_gap_ring[kNonPbRingSize]{};
static std::atomic<uint32_t> g_nonpb_gap_ring_wr{0};
static std::atomic<uint32_t> g_any_gap_ring[kNonPbRingSize]{};
static std::atomic<uint32_t> g_any_gap_ring_wr{0};
static std::atomic<uint32_t> g_full_gap_ring[kNonPbRingSize]{};
static std::atomic<uint32_t> g_full_gap_ring_wr{0};
static std::atomic<uint64_t> g_full_prev_end_qpc{0};
static std::atomic<uint64_t> g_nonpb_bucket_lt9{0};
static std::atomic<uint64_t> g_nonpb_bucket_9_17{0};
static std::atomic<uint64_t> g_nonpb_bucket_17_35{0};
static std::atomic<uint64_t> g_nonpb_bucket_35_150{0};
static std::atomic<uint64_t> g_full_blit_count{0};
static std::atomic<uint64_t> g_full_blit_us_sum{0};
static std::atomic<uint64_t> g_med_blit_count{0};
static std::atomic<uint64_t> g_med_blit_us_sum{0};
static std::atomic<uint64_t> g_any_canvas_prev_end_qpc{0};
static std::atomic<uint64_t> g_any_canvas_nonpb_intervals{0};
static std::atomic<uint64_t> g_any_canvas_nonpb_us_sum{0};
static std::atomic<uint64_t> g_nonpb_pwtimer_le10{0};
static std::atomic<uint64_t> g_nonpb_pwtimer_11_20{0};
static std::atomic<uint64_t> g_nonpb_pwtimer_21_40{0};
static std::atomic<uint64_t> g_nonpb_pwtimer_gt40{0};
// v3.7.36: Engine 71 (exp_viewport_fast_blit) timings + exact non-overlapping WM_PAINT render sub-stage breakdown
static std::atomic<uint64_t> g_e71_hits{0};
static std::atomic<uint64_t> g_e71_prep_us{0};
static std::atomic<uint64_t> g_e71_copy_us{0};
static std::atomic<uint64_t> g_e71_bitblt_us{0};
static std::atomic<uint64_t> g_e71_skip_scale{0};
static std::atomic<uint64_t> g_e71_aborts{0};
static std::atomic<int32_t>  g_e71_last_scale_milli{1000};
// v3.7.37: Visual FPS root-cause telemetry (unique pixel FPS, input arrival FPS, idle wait_in vs proc_in split, trigger msg)
static std::atomic<uint64_t> g_e71_prev_hash{0};
static std::atomic<uint64_t> g_e71_unique_frames{0};
static std::atomic<uint64_t> g_e71_dup_frames{0};
static std::atomic<uint64_t> g_e71_unique_prev_qpc{0};
static std::atomic<uint32_t> g_unique_full_ring[128]{};
static std::atomic<uint32_t> g_unique_full_ring_wr{0};
static std::atomic<uint64_t> g_med_prev_end_qpc{0};
static std::atomic<uint32_t> g_med_gap_ring[128]{};
static std::atomic<uint32_t> g_med_gap_ring_wr{0};

struct InputRateTracker {
    std::atomic<uint64_t> count{0};
    std::atomic<uint64_t> prev_qpc{0};
    std::atomic<uint32_t> ring[128]{};
    std::atomic<uint32_t> wr{0};
    void note(uint64_t now_q, uint64_t freq) noexcept {
        count.fetch_add(1, std::memory_order_relaxed);
        const uint64_t prev = prev_qpc.exchange(now_q, std::memory_order_relaxed);
        if (prev > 0 && now_q > prev) {
            const uint64_t gap_us = ((now_q - prev) * 1000000ULL) / freq;
            if (gap_us > 0 && gap_us <= 150000ULL) {
                const uint32_t slot = wr.fetch_add(1, std::memory_order_relaxed) & 127u;
                ring[slot].store(static_cast<uint32_t>(gap_us), std::memory_order_relaxed);
            }
        }
    }
};
static InputRateTracker g_in_mouse_drag{};
static InputRateTracker g_in_wintab{};
static InputRateTracker g_in_ptr{};
static InputRateTracker g_in_8002{};

static std::atomic<uint64_t> g_pacer_first_input_qpc{0};
static std::atomic<uint64_t> g_pacer_first_input_cyc{0};
static std::atomic<uint64_t> g_pacer_first_dirty_cyc{0};
static std::atomic<uint32_t> g_pacer_msgs_before_dirty{0};
static std::atomic<uint32_t> g_cur_dispatch_msg{0};
static std::atomic<uint64_t> g_trig_mouse{0};
static std::atomic<uint64_t> g_trig_wt{0};
static std::atomic<uint64_t> g_trig_ptr{0};
static std::atomic<uint64_t> g_trig_8002{0};
static std::atomic<uint64_t> g_trig_tmr{0};
static std::atomic<uint64_t> g_trig_oth{0};
static std::atomic<uint32_t> g_trig_last_oth{0};

struct SplitStageBucket {
    std::atomic<uint64_t> n{0};
    std::atomic<uint64_t> wait_in_us{0};
    std::atomic<uint64_t> proc_in_us{0};
    std::atomic<uint64_t> proc_in_cpu_us{0};
    std::atomic<uint64_t> wait_paint_us{0};
    std::atomic<uint64_t> render_us{0};
    std::atomic<uint64_t> blit_us{0};
    std::atomic<uint64_t> in_msgs{0};
    std::atomic<uint64_t> gap_us{0};
};
static SplitStageBucket g_split_full{};
static SplitStageBucket g_split_med{};
static SplitStageBucket g_slow_full{};
static SplitStageBucket g_slow_med{};

// v3.7.41: Engine 72 (DirectComposition + D3D11 Hardware Flip-Model Presenter) timings
static std::atomic<uint64_t> g_e72_large_hits{0};
static std::atomic<uint64_t> g_e72_small_hits{0};
static std::atomic<uint64_t> g_e72_prep_us{0};
static std::atomic<uint64_t> g_e72_copy_us{0};
static std::atomic<uint64_t> g_e72_present_us{0};
static std::atomic<uint64_t> g_e72_large_copy_us{0};
static std::atomic<uint64_t> g_e72_large_pres_us{0};

// v3.7.38: Engine 71v2 screen-sync epoch, CSP-originated dirty bbox, exact tile-diff stats, and slow-dispatch tracker
static std::atomic<uint64_t> g_blit_screen_epoch{1};
static std::atomic<bool>     g_csp_dirty_valid{false};
static std::atomic<int32_t>  g_csp_dirty_x0{0};
static std::atomic<int32_t>  g_csp_dirty_y0{0};
static std::atomic<int32_t>  g_csp_dirty_x1{0};
static std::atomic<int32_t>  g_csp_dirty_y1{0};

static std::atomic<uint64_t> g_e71_zero_skip{0};
static std::atomic<uint64_t> g_e71_partial_span{0};
static std::atomic<uint64_t> g_e71_bbox_blt{0};
static std::atomic<uint64_t> g_e71_full_blt{0};
static std::atomic<uint64_t> g_e71_bypass_epoch{0};
static std::atomic<uint64_t> g_e71_bypass_dirty{0};
static std::atomic<uint64_t> g_e71_bypass_clip{0};
static std::atomic<uint64_t> g_e71_bypass_fg{0};
static std::atomic<uint64_t> g_e71_bypass_timeout{0};
static std::atomic<uint64_t> g_e71_bypass_motion{0};
static std::atomic<uint64_t> g_e71_changed_tiles_sum{0};
static std::atomic<uint64_t> g_e71_total_tiles_sum{0};
static std::atomic<uint64_t> g_e71_blt_calls_sum{0};
static std::atomic<int32_t>  g_last_full_rect[4]{};
static std::atomic<int32_t>  g_last_med_rect[4]{};
static std::atomic<uint64_t> g_outside_bil_calls{0};
static std::atomic<uint64_t> g_outside_bil_us{0};
static std::atomic<uint64_t> g_outside_area_calls{0};
static std::atomic<uint64_t> g_outside_area_us{0};

static std::atomic<uint64_t> g_exact_uniq_prev_qpc{0};
static std::atomic<uint32_t> g_exact_uniq_ring[128]{};
static std::atomic<uint32_t> g_exact_uniq_ring_wr{0};
static std::atomic<uint64_t> g_exact_pan_prev_qpc{0};
static std::atomic<uint32_t> g_exact_pan_ring[128]{};
static std::atomic<uint32_t> g_exact_pan_ring_wr{0};
static std::atomic<uint64_t> g_exact_part_prev_qpc{0};
static std::atomic<uint32_t> g_exact_part_ring[128]{};
static std::atomic<uint32_t> g_exact_part_ring_wr{0};

struct SlowDispatchCat {
    std::atomic<uint64_t> n{0};
    std::atomic<uint64_t> us_sum{0};
    std::atomic<uint64_t> max_us{0};
    void note(uint64_t us) noexcept {
        n.fetch_add(1, std::memory_order_relaxed);
        us_sum.fetch_add(us, std::memory_order_relaxed);
        uint64_t cur = max_us.load(std::memory_order_relaxed);
        while (us > cur && !max_us.compare_exchange_weak(cur, us, std::memory_order_relaxed)) {}
    }
};
static SlowDispatchCat       g_sdisp_mouse{};
static SlowDispatchCat       g_sdisp_wt{};
static SlowDispatchCat       g_sdisp_8002{};
static SlowDispatchCat       g_sdisp_tmr{};
static SlowDispatchCat       g_sdisp_ncpaint{};
static SlowDispatchCat       g_sdisp_oth{};
static std::atomic<uint32_t> g_sdisp_last_oth_msg{0};
static std::atomic<uint64_t> g_sdisp_last_oth_us{0};
static std::atomic<uint64_t> g_sdisp_last_tmr_id{0};
static std::atomic<uint64_t> g_sdisp_last_tmr_us{0};
static std::atomic<uintptr_t> g_sdisp_last_ncp_hwnd{0};
static std::atomic<uint64_t> g_sdisp_last_ncp_us{0};

static inline uint64_t rb_qpc_now() noexcept {
    LARGE_INTEGER li{};
    QueryPerformanceCounter(&li);
    return static_cast<uint64_t>(li.QuadPart);
}
static inline uint64_t rb_qpc_to_us(uint64_t dt) noexcept {
    static const uint64_t s_f = []() noexcept {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return (f.QuadPart > 0) ? static_cast<uint64_t>(f.QuadPart) : 10000000ULL;
    }();
    return (dt * 1000000ULL) / s_f;
}
static inline uint64_t rb_now_us() noexcept {
    static const uint64_t s_epoch = rb_qpc_now();
    const uint64_t now = rb_qpc_now();
    return (now >= s_epoch) ? rb_qpc_to_us(now - s_epoch) : 0ULL;
}
static WmTimerStarvationGuard g_wm_timer_guard;
struct RenderFrameAcc {
    bool     active          = false;
    bool     in_pfor         = false;
    bool     in_sub          = false;
    uint64_t entry_qpc       = 0;
    ULONG64  entry_cyc       = 0;
    uint64_t start_comp_hits = 0;
    uint64_t start_comp_miss = 0;
    uint64_t pfor_comp_ticks = 0;
    uint64_t pfor_near_ticks = 0;
    uint64_t pfor_bil_ticks  = 0;
    uint64_t pfor_box_ticks  = 0;
    uint64_t pfor_mix_ticks  = 0;
    uint64_t pfor_oth_ticks  = 0;
    uint32_t pfor_calls      = 0;
    uint64_t top_comp_ticks  = 0;
    uint64_t top_vp_ticks    = 0;
    uint64_t clear_ticks     = 0;
    uint64_t comprect_ticks  = 0;
    uint64_t fill_ticks      = 0;
    uint64_t copy_ticks      = 0;
    uint64_t overlay_ticks   = 0;
    uint32_t overlay_calls   = 0;
    uint64_t bil_off_ticks   = 0;
    uint32_t bil_off_calls   = 0;
    uint64_t area_off_ticks  = 0;
    uint32_t area_off_calls  = 0;
    // v3.7.41: Unmask render.resid (2.19ms) using existing hooks + real thread CPU cycles!
    uint64_t gdi_txt_ticks   = 0;
    uint32_t gdi_txt_calls   = 0;
    uint64_t blk_top_ticks   = 0;
    uint32_t blk_top_calls   = 0;
    uint64_t slab_lk_ticks   = 0;
    uint32_t slab_lk_calls   = 0;
    uint64_t ux_draw_ticks   = 0;
    uint32_t ux_draw_calls   = 0;
    uint64_t dyncast_ticks   = 0;
    uint32_t dyncast_calls   = 0;
    uint64_t inv_pt_ticks    = 0;
    uint32_t inv_pt_calls    = 0;
    void begin(uint64_t now_q, uint64_t ch, uint64_t cm, bool skip_cyc = false) noexcept {
        *this = RenderFrameAcc{};
        active          = true;
        entry_qpc       = now_q;
        if (!skip_cyc) {
            QueryThreadCycleTime(GetCurrentThread(), &entry_cyc);
        }
        start_comp_hits = ch;
        start_comp_miss = cm;
    }
};
static thread_local RenderFrameAcc tl_rf{};
static std::atomic<bool>     g_rb_pfor_tracking{false};
static std::atomic<uint32_t> g_rb_pfor_mask{0};
static std::atomic<uint64_t> g_pfor_oth_last_rva{0};
static inline void rb_mark_pfor_bit(uint32_t bit) noexcept {
    if (g_rb_pfor_tracking.load(std::memory_order_relaxed)) {
        if ((g_rb_pfor_mask.load(std::memory_order_relaxed) & bit) == 0u) {
            g_rb_pfor_mask.fetch_or(bit, std::memory_order_relaxed);
        }
    }
}
struct ScopedRbSubTimer {
    uint64_t* slot_  = nullptr;
    uint32_t* count_ = nullptr;
    uint64_t  t0_    = 0;
    explicit ScopedRbSubTimer(uint64_t* slot, uint32_t* count = nullptr) noexcept {
        if (tl_rf.active && !tl_rf.in_pfor && !tl_rf.in_sub) {
            tl_rf.in_sub = true;
            slot_  = slot;
            count_ = count;
            t0_    = rb_qpc_now();
        }
    }
    ~ScopedRbSubTimer() noexcept {
        if (slot_) {
            const uint64_t t1 = rb_qpc_now();
            if (t1 > t0_) *slot_ += (t1 - t0_);
            if (count_) ++(*count_);
            tl_rf.in_sub = false;
        }
    }
};
struct RenderBreakdownGlobal {
    std::atomic<uint64_t> frames{0};
    std::atomic<uint64_t> total_us{0};
    std::atomic<uint64_t> pfor_comp_us{0};
    std::atomic<uint64_t> pfor_near_us{0};
    std::atomic<uint64_t> pfor_bil_us{0};
    std::atomic<uint64_t> pfor_box_us{0};
    std::atomic<uint64_t> pfor_mix_us{0};
    std::atomic<uint64_t> pfor_oth_us{0};
    std::atomic<uint64_t> pfor_calls{0};
    std::atomic<uint64_t> top_comp_us{0};
    std::atomic<uint64_t> top_vp_us{0};
    std::atomic<uint64_t> clear_us{0};
    std::atomic<uint64_t> comprect_us{0};
    std::atomic<uint64_t> fill_us{0};
    std::atomic<uint64_t> copy_us{0};
    std::atomic<uint64_t> overlay_us{0};
    std::atomic<uint64_t> overlay_calls{0};
    std::atomic<uint64_t> bil_off_us{0};
    std::atomic<uint64_t> bil_off_calls{0};
    std::atomic<uint64_t> area_off_us{0};
    std::atomic<uint64_t> area_off_calls{0};
    std::atomic<uint64_t> gdi_txt_us{0};
    std::atomic<uint64_t> gdi_txt_calls{0};
    std::atomic<uint64_t> blk_top_us{0};
    std::atomic<uint64_t> blk_top_calls{0};
    std::atomic<uint64_t> slab_lk_us{0};
    std::atomic<uint64_t> slab_lk_calls{0};
    std::atomic<uint64_t> ux_draw_us{0};
    std::atomic<uint64_t> ux_draw_calls{0};
    std::atomic<uint64_t> dyncast_us{0};
    std::atomic<uint64_t> dyncast_calls{0};
    std::atomic<uint64_t> inv_pt_us{0};
    std::atomic<uint64_t> inv_pt_calls{0};
    std::atomic<uint64_t> render_cpu_us{0};
    std::atomic<uint64_t> comp_hits{0};
    std::atomic<uint64_t> comp_misses{0};
};
static RenderBreakdownGlobal g_rb_stats[2]{}; // 0=all, 1=full_vp
static inline void rb_commit_bucket(int idx, uint64_t total_ticks, const RenderFrameAcc& rf,
                                    uint64_t end_hits, uint64_t end_miss, ULONG64 end_cyc) noexcept {
    auto& b = g_rb_stats[idx];
    b.frames.fetch_add(1, std::memory_order_relaxed);
    b.total_us.fetch_add(rb_qpc_to_us(total_ticks), std::memory_order_relaxed);
    b.pfor_comp_us.fetch_add(rb_qpc_to_us(rf.pfor_comp_ticks), std::memory_order_relaxed);
    b.pfor_near_us.fetch_add(rb_qpc_to_us(rf.pfor_near_ticks), std::memory_order_relaxed);
    b.pfor_bil_us.fetch_add(rb_qpc_to_us(rf.pfor_bil_ticks), std::memory_order_relaxed);
    b.pfor_box_us.fetch_add(rb_qpc_to_us(rf.pfor_box_ticks), std::memory_order_relaxed);
    b.pfor_mix_us.fetch_add(rb_qpc_to_us(rf.pfor_mix_ticks), std::memory_order_relaxed);
    b.pfor_oth_us.fetch_add(rb_qpc_to_us(rf.pfor_oth_ticks), std::memory_order_relaxed);
    b.pfor_calls.fetch_add(rf.pfor_calls, std::memory_order_relaxed);
    b.top_comp_us.fetch_add(rb_qpc_to_us(rf.top_comp_ticks), std::memory_order_relaxed);
    b.top_vp_us.fetch_add(rb_qpc_to_us(rf.top_vp_ticks), std::memory_order_relaxed);
    b.clear_us.fetch_add(rb_qpc_to_us(rf.clear_ticks), std::memory_order_relaxed);
    b.comprect_us.fetch_add(rb_qpc_to_us(rf.comprect_ticks), std::memory_order_relaxed);
    b.fill_us.fetch_add(rb_qpc_to_us(rf.fill_ticks), std::memory_order_relaxed);
    b.copy_us.fetch_add(rb_qpc_to_us(rf.copy_ticks), std::memory_order_relaxed);
    b.overlay_us.fetch_add(rb_qpc_to_us(rf.overlay_ticks), std::memory_order_relaxed);
    b.overlay_calls.fetch_add(rf.overlay_calls, std::memory_order_relaxed);
    b.bil_off_us.fetch_add(rb_qpc_to_us(rf.bil_off_ticks), std::memory_order_relaxed);
    b.bil_off_calls.fetch_add(rf.bil_off_calls, std::memory_order_relaxed);
    b.area_off_us.fetch_add(rb_qpc_to_us(rf.area_off_ticks), std::memory_order_relaxed);
    b.area_off_calls.fetch_add(rf.area_off_calls, std::memory_order_relaxed);
    b.gdi_txt_us.fetch_add(rb_qpc_to_us(rf.gdi_txt_ticks), std::memory_order_relaxed);
    b.gdi_txt_calls.fetch_add(rf.gdi_txt_calls, std::memory_order_relaxed);
    b.blk_top_us.fetch_add(rb_qpc_to_us(rf.blk_top_ticks), std::memory_order_relaxed);
    b.blk_top_calls.fetch_add(rf.blk_top_calls, std::memory_order_relaxed);
    b.slab_lk_us.fetch_add(rb_qpc_to_us(rf.slab_lk_ticks), std::memory_order_relaxed);
    b.slab_lk_calls.fetch_add(rf.slab_lk_calls, std::memory_order_relaxed);
    b.ux_draw_us.fetch_add(rb_qpc_to_us(rf.ux_draw_ticks), std::memory_order_relaxed);
    b.ux_draw_calls.fetch_add(rf.ux_draw_calls, std::memory_order_relaxed);
    b.dyncast_us.fetch_add(rb_qpc_to_us(rf.dyncast_ticks), std::memory_order_relaxed);
    b.dyncast_calls.fetch_add(rf.dyncast_calls, std::memory_order_relaxed);
    b.inv_pt_us.fetch_add(rb_qpc_to_us(rf.inv_pt_ticks), std::memory_order_relaxed);
    b.inv_pt_calls.fetch_add(rf.inv_pt_calls, std::memory_order_relaxed);
    if (end_cyc > rf.entry_cyc) {
        b.render_cpu_us.fetch_add(static_cast<uint64_t>((end_cyc - rf.entry_cyc) / 4500ULL), std::memory_order_relaxed);
    }
    if (end_hits >= rf.start_comp_hits) b.comp_hits.fetch_add(end_hits - rf.start_comp_hits, std::memory_order_relaxed);
    if (end_miss >= rf.start_comp_miss) b.comp_misses.fetch_add(end_miss - rf.start_comp_miss, std::memory_order_relaxed);
}

// Padded Gen-0 backing storage (+1KB/+2KB headroom so future hot-reloaded builds can append
// new config/stats fields without breaking HotReloadHostContext ABI compatibility!)
struct alignas(64) PaddedTurboConfig {
    TurboConfig val{};
    uint8_t     abi_pad[1024]{};
};
struct alignas(64) PaddedTurboStats {
    TurboStats  val{};
    uint8_t     abi_pad[2048]{};
};

static PaddedTurboConfig          g_cfg_storage;
static PaddedTurboStats           g_stats_storage;
static std::atomic<bool>          g_live_enabled_storage{true};
static TurboWorkerPool            g_pool_storage;
static ParallelForPool            g_pfor_pool_storage;
static InvalidateRectCoalescer    g_inv_coalescer_storage;
static VirtualTileSlabPool        g_slab_pool_storage;
static AutoToolSwitcher           g_auto_tool_storage;
static RunningFileHistoryEngine   g_file_history_storage;
static TurboFeaturesPanel         g_features_panel_storage;
static ExpandedAutoActionsEngine  g_expanded_actions;
static IndirectHookPool           g_hot_pool_storage;

// Pointer-backed shared state (Gen 0 points to local storage; Gen N binds Gen 0's pointers!)
static TurboConfig*               g_p_cfg            = &g_cfg_storage.val;
static TurboStats*                g_p_stats          = &g_stats_storage.val;
static std::atomic<bool>*         g_p_live_enabled   = &g_live_enabled_storage;
static TurboWorkerPool*           g_p_pool           = &g_pool_storage;
static ParallelForPool*           g_p_pfor_pool      = &g_pfor_pool_storage;
static InvalidateRectCoalescer*   g_p_inv_coalescer  = &g_inv_coalescer_storage;
static VirtualTileSlabPool*       g_p_slab_pool      = &g_slab_pool_storage;
static AutoToolSwitcher*          g_p_auto_tool      = &g_auto_tool_storage;
static RunningFileHistoryEngine*  g_p_file_history   = &g_file_history_storage;
static TurboFeaturesPanel*        g_p_features_panel = &g_features_panel_storage;
static IndirectHookPool*          g_hot_pool         = &g_hot_pool_storage;

#define g_cfg            (*g_p_cfg)
#define g_cfg_ext        (*turbo_config_ext_ptr(g_p_cfg))
#define g_stats          (*g_p_stats)
#define g_live_enabled   (*g_p_live_enabled)
#define g_pool           (*g_p_pool)
#define g_pfor_pool      (*g_p_pfor_pool)
#define g_inv_coalescer  (*g_p_inv_coalescer)
#define g_slab_pool      (*g_p_slab_pool)
#define g_auto_tool      (*g_p_auto_tool)
#define g_file_history   (*g_p_file_history)
#define g_features_panel (*g_p_features_panel)

static inline CommandBarGroupsConfig current_cmdbar_groups_cfg() noexcept {
    CommandBarGroupsConfig c{};
    c.enabled             = g_cfg.enabled && g_cfg_ext.exp_command_bar_groups && g_live_enabled.load(std::memory_order_relaxed);
    c.pill_pos            = g_cfg_ext.cmdbar_group_pill_pos;
    c.next_hotkey         = g_cfg_ext.cmdbar_group_next_hotkey;
    c.menu_hotkey         = g_cfg_ext.cmdbar_group_menu_hotkey;
    c.tool_sounds_enabled = g_cfg_ext.tool_sounds_enabled;
    return c;
}

static std::atomic<uint64_t> g_last_interactive_ms{0ULL};
static std::atomic<int32_t>  g_in_playback_prerender{0};

static inline void note_interactive_activity() noexcept {
    g_last_interactive_ms.store(GetTickCount64(), std::memory_order_relaxed);
}

static void fg_timer_set(bool want_active) noexcept {
    const bool prev = g_fg_1ms_timer_active.exchange(want_active, std::memory_order_acq_rel);
    if (!prev && want_active) {
        timeBeginPeriod(1);
    } else if (prev && !want_active) {
        timeEndPeriod(1);
    }
}

static void fg_timer_refresh_throttled(bool force = false) noexcept {
    const bool want_feature = g_live_enabled.load(std::memory_order_relaxed) && g_cfg.accel_timeline_timer;
    if (!want_feature) {
        fg_timer_set(false);
        return;
    }
    const uint64_t now = GetTickCount64();
    if (!force) {
        const uint64_t prev = g_fg_1ms_last_check_ms.load(std::memory_order_relaxed);
        if (now >= prev && (now - prev) < 500ULL) return;
    }
    g_fg_1ms_last_check_ms.store(now, std::memory_order_relaxed);
    HWND fg = GetForegroundWindow();
    DWORD fg_pid = 0;
    if (fg) GetWindowThreadProcessId(fg, &fg_pid);
    if (fg_pid != GetCurrentProcessId()) {
        fg_timer_set(false);
        return;
    }
    // Activity-gated 1ms Windows kernel timer: keep 1ms tick while drawing, panning, zooming,
    // or playing (and for 3s afterward), then drop cleanly back to OS default 15.6ms when idle
    // so idle CSP stops draining laptop battery or waking every process at 1,000 Hz!
    const uint64_t last_act = g_last_interactive_ms.load(std::memory_order_relaxed);
    const bool recently_active = (last_act != 0ULL && now >= last_act && (now - last_act) < 3000ULL);
    const bool playing = (g_stats.playback_active_timers.load(std::memory_order_relaxed) > 0) ||
                         (g_in_playback_prerender.load(std::memory_order_relaxed) > 0);
    fg_timer_set(recently_active || playing || timeline_3d_state().is_brush_down_active());
}

static uint32_t                   g_my_generation = 0;
static bool                       g_is_hot_child  = false;
static void (*g_host_log_init_fn)(const char*) = nullptr;
static ActiveGenCallbacks         g_active_gen_cb{};
static std::atomic<bool>          g_hot_reload_requested{false};
static std::atomic<bool>          g_hot_reload_in_flight{false};
static char                       g_loaded_core_sha256[65]{};
static uint32_t                   g_next_hot_gen = 1;

// Per-generation local engine instances (each hot-reloaded generation gets fresh optimized code!)
static UXD2DBitmapCache          g_ui_cache;
static SQLiteTurbo               g_sqlite_turbo;
static SQLiteWinAccessNegCache   g_winaccess_cache;
static HotspotProfiler           g_profiler;
static RTDynamicCastVtableCache  g_dyncast_cache;
static GDITextTurboCache         g_gdi_text_cache;
static GDITextMeasureCache       g_gdi_measure_cache;
static WinPointMicroCache        g_win_pt_cache;
static CompositeTileCache g_comp_cache;
static PrefSlateScalingCache     g_pref_slate_cache;
static SQLiteSchemaCacheFastSkip g_schema_fast_skip;
static TurboViewportNearestAVX2  g_viewport_nearest;
static TurboPreferencesUI        g_prefs_ui;
static Unpremul3DReadbackEngine  g_unpremul_3d;
static MacroTile3DRenderer       g_macro_3d;
static Render3DLayerTileCache    g_render3d_cache;
static thread_local int32_t      t_in_composite_or_3d = 0;
// Engine 82 PR 1C (I-MAT-CTX): > 0 while CspSandbox runs EnsureRendered / EnsureMask on this thread.
// The composite tile cache is bypassed (CSP must really render), tile-write hooks stay live.
static thread_local int32_t      t_e82_mat_bypass_composite_cache = 0;
static thread_local int32_t      t_in_canvas_viewport_op = 0;
static thread_local int32_t      t_in_pure_ui_overlay_op = 0;
static std::atomic<int32_t>      g_in_canvas_viewport_op_active{0};
static std::atomic<int32_t>      g_in_pure_ui_overlay_op_active{0};
struct ScopedCanvasViewportOp {
    ScopedCanvasViewportOp() noexcept  { ++t_in_canvas_viewport_op; g_in_canvas_viewport_op_active.fetch_add(1, std::memory_order_relaxed); }
    ~ScopedCanvasViewportOp() noexcept { g_in_canvas_viewport_op_active.fetch_sub(1, std::memory_order_relaxed); --t_in_canvas_viewport_op; }
};
struct ScopedPureUiOverlayOp {
    ScopedPureUiOverlayOp() noexcept  { ++t_in_canvas_viewport_op; ++t_in_pure_ui_overlay_op; g_in_canvas_viewport_op_active.fetch_add(1, std::memory_order_relaxed); g_in_pure_ui_overlay_op_active.fetch_add(1, std::memory_order_relaxed); }
    ~ScopedPureUiOverlayOp() noexcept { g_in_pure_ui_overlay_op_active.fetch_sub(1, std::memory_order_relaxed); g_in_canvas_viewport_op_active.fetch_sub(1, std::memory_order_relaxed); --t_in_pure_ui_overlay_op; --t_in_canvas_viewport_op; }
};
static ExternalChunkIndexCache   g_extchunk_cache;
static OffscreenScanTurbo        g_offscreen_scan;
static AreaResampleTurbo         g_area_resample;
static BilinearResampleTurbo     g_bilinear_resample;
static BicubicResampleTurbo      g_bicubic_resample;
static ResampleRectTurbo         g_resample_rect;
static ToolPropertyRebuildCoalescer g_toolopt_coalescer;
static SmoothViewportEngine      g_smooth_viewport;
static CanvasSetZoomCoreFn       g_orig_canvas_set_zoom = nullptr;
static CanvasSetRotationCoreFn   g_orig_canvas_set_rot  = nullptr;
static RotateToolMouseDownFn     g_orig_rotate_tool_down = nullptr;
static RotateToolMouseDragFn     g_orig_rotate_tool_drag = nullptr;
static ScreenBlitMtEngine        g_screen_blit_mt;
// Engine 83 PR 1: process-wide DirectComposition owner (Canvas = Engine 82 / 72, Timeline = Engine 83).
static CompositionHost           g_composition_host;
static D3D11FlipPresenter        g_d3d11_presenter;
[[maybe_unused]] static const bool g_composition_host_bound =
    (g_d3d11_presenter.set_composition_host(&g_composition_host), true);
// Engine 83 PR 2: GPU Timeline (CompositionLayer::Timeline). Module-local stats; zero Gen-0 ABI impact.
static TimelineGpu               g_timeline_gpu;
static void e83_sync_settings();
static TopDownFrameTracer        g_topdown_tracer;
static SlowPinForensicRecorder   g_slow_pin_rec;
static WmPaintResidualSampler    g_wmpaint_sampler;
static AutoBenchHarness          g_autobench;
static std::atomic<uint64_t>     g_td_prev_near_tiles{0};
static thread_local bool         tl_e69_paint_active = false;
static thread_local ViewportPixelProbe tl_td_probe{};
static CanvasMtTurboEngine       g_canvas_mt;
static PWOffClearRectFn          g_orig_pwoff_clear_rect = nullptr;
static DrawOverlayPixelFn        g_orig_draw_overlay_px  = nullptr;
static PWOffCompositeRectFn      g_orig_pwoff_comp_rect  = nullptr;
static PWOffFillRectFn           g_orig_pwoff_fill_rect  = nullptr;
static PropBagGetInt32Fn         g_orig_prop_bag_int     = nullptr;
static PWOffCopyRectSimpleFn     g_orig_pwoff_copy_rect  = nullptr;
static DrawOverlayLineFn         g_orig_draw_overlay_line= nullptr;
static DrawOverlayIntLineFn      g_orig_draw_overlay_int_line = nullptr;
using TileSlabLockSlotFn     = void*(__fastcall*)(uint8_t* slab, uint8_t** slot_ref, int32_t read_only);
using PWOffLockTileFn        = void*(__fastcall*)(void* off, int32_t tile_idx, int32_t write_mode, void* fallback_tile);
using ViewportBilinear1PxFn  = void(__fastcall*)(uint8_t* dst_rgb, uint8_t* dst_alpha, const uint32_t* src_rgb, const uint8_t* src_alpha, const int32_t* pos_fp8);
static FillTileSubRectFn         g_orig_fill_tile_subrect     = nullptr;
static FillTileFullFn            g_orig_fill_tile_full        = nullptr;
static MacroTile3DRenderer::ReadbackMgrBeginFn g_orig_3d_readback_begin = nullptr;
static MacroTile3DRenderer::Resize3DFboFn      g_orig_3d_resize_fbo_main   = nullptr;
static MacroTile3DRenderer::Resize3DFboFn      g_orig_3d_resize_fbo_simple = nullptr;
static TileSlabLockSlotFn        g_orig_tile_slab_lock_slot   = nullptr;
static TileSlabSwapIoFn          g_orig_tile_slab_swap_in     = nullptr;
static TileSlabSwapIoFn          g_orig_tile_slab_swap_out    = nullptr;
static CspMemPressureMonitor     g_mem_pressure;
static CoalescedSwapIoEngine     g_swap_io_coalesce;
using RenderPreCacheFrameFn    = void(__fastcall*)(void* sp_canvas_view, double frame);
using ClearPreCacheFn          = void(__fastcall*)(void* renderer);
using LoadPreCachedFrameFn     = void(__fastcall*)(void* renderer, int32_t* out_loaded, int32_t frame_int);
using PlayMgrStartFn           = int32_t(__fastcall*)(void* mgr, void* a2, void* a3, void* a4, void* a5);
using PlayStartCmdFn           = int32_t(__fastcall*)(void* mgr, void* play_settings, int32_t clear_precache);
static RenderPreCacheFrameFn     g_orig_render_precache_frame = nullptr;
static ClearPreCacheFn           g_orig_clear_precache        = nullptr;
static LoadPreCachedFrameFn      g_orig_load_precached_frame  = nullptr;
static PlayMgrStartFn            g_orig_play_mgr_start        = nullptr;
static PlayMgrStopFn             g_orig_play_mgr_stop         = nullptr;
static PlayStartCmdFn            g_orig_play_start_cmd        = nullptr;
static std::atomic<int32_t>      g_pool_prerender_warm_depth{0};
struct ScopedPreRenderPoolWarm {
    bool active = false;
    explicit ScopedPreRenderPoolWarm(bool enable) noexcept : active(enable) {
        if (active && g_pool_prerender_warm_depth.fetch_add(1, std::memory_order_acq_rel) == 0) {
            g_fast_canvas_pool.set_in_frame(true);
            g_resample_pool.set_in_frame(true);
            g_gpu_bicubic.begin_prerender_session(g_cfg_ext.exp_gpu_bicubic_resample != 0);
        }
    }
    ~ScopedPreRenderPoolWarm() noexcept {
        if (active && g_pool_prerender_warm_depth.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            g_fast_canvas_pool.set_in_frame(false);
            g_resample_pool.set_in_frame(false);
            g_gpu_bicubic.release_ring_host_ram();
        }
    }
};
static std::atomic<void*>        g_last_precache_renderer{nullptr};
static std::atomic<int32_t>      g_cold_bench_ui_req{0};
static std::atomic<bool>         g_cold_bench_force_cold{false};
static std::atomic<bool>         g_cold_bench_dump_frames{false};
static std::atomic<bool>         g_cold_bench_prof_cancel{false};
static char                      g_cold_bench_dump_prefix[128]{};
static char                      g_cold_bench_dump_summary[1024]{};
static std::atomic<uint64_t>     g_prerender_frames{0};
static std::atomic<uint64_t>     g_prerender_tile_hits{0};
static std::atomic<uint64_t>     g_prerender_tile_misses{0};
static std::atomic<uint64_t>     g_undo_pure_raster_edits{0};
static std::atomic<uint64_t>     g_undo_full_epoch_bumps{0};
static std::atomic<uint64_t>     g_undo_batch_raster_hits{0};
static thread_local int32_t      t_in_raster_commit_depth = 0;

// Bounded ring-set of known pure-raster PWDoCommand* pointers recorded by PWUndoModel::NotifySingle
// so PWUndoModel::NotifyBatch (Ctrl+Z / Ctrl+Y) preserves Render Preview tile cache across pure-raster
// undos/redos while bumping full epochs for any unknown or structural/3D/layer command!
class PureRasterUndoSet {
public:
    static constexpr size_t kCap = 1024;
    void record(void* action_ptr) noexcept {
        if (!action_ptr) return;
        std::lock_guard<std::mutex> lk(mu_);
        ring_[head_ % kCap] = action_ptr;
        ++head_;
        if (count_ < kCap) ++count_;
    }
    void clear() noexcept {
        std::lock_guard<std::mutex> lk(mu_);
        head_  = 0;
        count_ = 0;
    }
    bool contains(void* action_ptr) const noexcept {
        if (!action_ptr) return false;
        std::lock_guard<std::mutex> lk(mu_);
        for (size_t i = 0; i < count_; ++i) {
            if (ring_[i] == action_ptr) return true;
        }
        return false;
    }
private:
    mutable std::mutex mu_;
    void*  ring_[kCap]{};
    size_t head_  = 0;
    size_t count_ = 0;
};
static PureRasterUndoSet g_pure_raster_undo_set;

// Playback-start QPC latency profiler & zero-copy pre-cache telemetry
struct PlayStartLatencyStats {
    std::atomic<uint64_t> starts{0};
    std::atomic<uint64_t> last_total_us{0};
    std::atomic<uint64_t> last_preloop_us{0};
    std::atomic<uint64_t> last_loop_us{0};
    std::atomic<uint64_t> last_postloop_us{0};
    std::atomic<uint64_t> last_ctrl_start_us{0};
    std::atomic<uint64_t> last_to_first_emit_us{0};
    std::atomic<uint64_t> last_frames{0};
    std::atomic<uint64_t> last_zc_skips{0};
    std::atomic<uint64_t> last_load_hits{0};
    std::atomic<uint64_t> last_load_misses{0};
    std::atomic<uint64_t> total_zc_skips{0};
    std::atomic<uint64_t> total_load_hits{0};
    std::atomic<uint64_t> total_load_misses{0};
    std::atomic<uint64_t> total_clear_calls{0};
    std::atomic<uint64_t> last_clear_caller_rva{0};
    std::atomic<uint64_t> last_clear_caller2_rva{0};
    std::atomic<int32_t>  last_clear_flag{0};
    std::atomic<uint64_t> pending_play_done_qpc{0};
};
static PlayStartLatencyStats g_play_start_stats;

struct PlayStartTraceCtx {
    bool     active            = false;
    uint64_t t_enter           = 0;
    uint64_t t_first_pre       = 0;
    uint64_t t_last_pre_end    = 0;
    uint64_t t_ctrl_enter      = 0;
    uint64_t t_ctrl_exit       = 0;
    uint64_t frames            = 0;
    uint64_t zc_skips          = 0;
    uint64_t load_hits         = 0;
    uint64_t load_misses       = 0;
    int32_t  clear_flag        = 0;
};
static thread_local PlayStartTraceCtx tl_play_start;

static void enforce_mem_pressure(bool force = false) noexcept {
    if (!g_live_enabled.load(std::memory_order_relaxed)) return;
    const uint64_t cur_comp = g_comp_cache.bytes_used();
    const uint64_t cur_slab = g_slab_pool.cached_bytes();
    MemPressureBudgets b{};
    if (!g_mem_pressure.maybe_refresh(
            cur_comp, cur_slab,
            g_cfg.composite_cache_mb, g_cfg.tile_slab_pool_mb,
            b, force)) {
        return;
    }

    g_gpu_playback.set_csp_mem_state(b.mem_limit_bytes, b.priv_usage_bytes);

    // 0. Release idle GPU bicubic host prefetch ring RAM under memory pressure before CSP swaps slabs!
    if (b.under_pressure || b.priv_usage_bytes > b.mem_limit_bytes) {
        g_gpu_bicubic.release_ring_host_ram();
        const uint64_t cur_3d = g_render3d_cache.bytes_used();
        if (cur_3d > 0ULL) {
            const size_t target_3d = compute_render3d_cache_target_bytes(b);
            if (cur_3d > target_3d + (16ULL * 1024ULL * 1024ULL)) {
                g_render3d_cache.trim_to_bytes(target_3d);
            }
        }
    }

    // 1. Dynamically steer VirtualTileSlabPool (E27) — 100% Gen-0 ABI-safe!
    if (b.pause_slab_pool || cur_slab > b.eff_slab_pool_bytes + (32ULL * 1024ULL * 1024ULL)) {
        if (cur_slab > 0ULL && g_mem_pressure.try_begin_drain()) {
            g_slab_pool.drain();
            g_mem_pressure.note_slab_drain();
            g_stats.slab_pool_bytes.store(g_slab_pool.cached_bytes(), std::memory_order_relaxed);
            g_mem_pressure.end_drain();
        }
    }
    const uint32_t eff_slab_mb = static_cast<uint32_t>(
        (b.eff_slab_pool_bytes >= 32ULL * 1024ULL * 1024ULL)
            ? (b.eff_slab_pool_bytes / (1024ULL * 1024ULL))
            : 32ULL
    );
    g_slab_pool.set_budget_mb(eff_slab_mb);

    // 2. Dynamically steer CompositeTileCache (E15)
    if (b.pause_comp_cache || cur_comp > b.eff_comp_cache_bytes + (32ULL * 1024ULL * 1024ULL)) {
        const size_t target = b.pause_comp_cache ? 0u : static_cast<size_t>(b.eff_comp_cache_bytes);
        const uint64_t ev = g_comp_cache.trim_to_bytes(target);
        if (ev > 0ULL) {
            g_mem_pressure.note_comp_trim();
            static std::atomic<int> s_trim_logs{0};
            if (s_trim_logs.fetch_add(1, std::memory_order_relaxed) < 8) {
                FILE* df = nullptr;
                if (_wfopen_s(&df, paths::diag_log_path(), L"a") == 0 && df) {
                    std::fprintf(df, "[MEM-TRIM] ev=%llu cur=%.1f->target=%.1fMB priv=%.1f limit=%.1f slab=%.1f pause=%d\n",
                        static_cast<unsigned long long>(ev),
                        static_cast<double>(cur_comp) / (1024.0 * 1024.0),
                        static_cast<double>(target) / (1024.0 * 1024.0),
                        static_cast<double>(b.priv_usage_bytes) / (1024.0 * 1024.0),
                        static_cast<double>(b.mem_limit_bytes) / (1024.0 * 1024.0),
                        static_cast<double>(b.csp_slab_bytes) / (1024.0 * 1024.0),
                        b.pause_comp_cache ? 1 : 0);
                    std::fclose(df);
                }
            }
            if (g_cfg.enable_stats) {
                g_stats.comp_cache_evictions.fetch_add(ev, std::memory_order_relaxed);
                g_stats.comp_cache_bytes.store(g_comp_cache.bytes_used(), std::memory_order_relaxed);
                g_stats.comp_cache_entries.store(g_comp_cache.entries_count(), std::memory_order_relaxed);
            }
        }
    }
    const uint32_t eff_comp_mb = static_cast<uint32_t>(
        (b.eff_comp_cache_bytes >= 64ULL * 1024ULL * 1024ULL)
            ? (b.eff_comp_cache_bytes / (1024ULL * 1024ULL))
            : 64ULL
    );
    g_comp_cache.set_budget_mb(eff_comp_mb);
}
static PWOffLockTileFn           g_orig_pwoff_lock_tile       = nullptr;
static std::atomic<uint64_t>     g_diag_lt_lt256{0};
static std::atomic<uint64_t>     g_diag_lt_ge256{0};
static std::atomic<uint64_t>     g_diag_lt_def_fill{0};
static ViewportBilinear1PxFn     g_orig_viewport_bilinear_1px = nullptr;
static GetMonInfoDpiFn           g_orig_mon_dpi               = nullptr;
using PreTranslateMsgFn = int32_t(__fastcall*)(const MSG* msg);
static DragHandlerFn             g_orig_drag_handler          = nullptr;
static PreTranslateMsgFn         g_orig_pretranslate_msg      = nullptr;
static MoveWindowFn              g_orig_MoveWindow            = nullptr;
static EnumDisplayMonitorsFn     g_orig_EnumDisplayMonitors   = nullptr;
static PaletteDragCoalescer      g_drag_coalescer;
static std::atomic<HWND>         g_ui_panel_msg_hwnd{nullptr};
static std::atomic<int>          g_pending_panel_action{0}; // 1=toggle, 2=show

static std::atomic<bool>   g_initialized{false};
static std::atomic<bool>   g_stop_flusher{false};
static std::atomic<bool>   g_profile_active_ui{false}; // set BEFORE refresh_title_tag()!
static std::atomic<bool>   g_profile_saved_flash{false};
static std::atomic<bool>   g_profile_cancel{false};
static std::atomic<DWORD>  g_ui_tid{0};
static uint64_t            g_exe_base = 0;
static HANDLE              g_flusher_thread = nullptr;
static HANDLE              g_recorder_thread = nullptr;
static int                 g_active_engines_count = 0;

// Active timeline PWTimer* registry for balanced timeBeginPeriod(1) / timeEndPeriod(1)
static std::mutex                  g_playback_mtx;
static std::unordered_set<void*>   g_active_playback_timers;
static thread_local bool           g_in_timeline_start = false;
static thread_local int            g_in_db_chunk_open  = 0;

static void log_init(const char* msg) {
    if (g_host_log_init_fn) {
        g_host_log_init_fn(msg);
        return;
    }
    FILE* f = nullptr;
    paths::ensure_log_dir();
    if (_wfopen_s(&f, paths::init_log_path(), L"a") == 0 && f) {
        std::fprintf(f, "%s\n", msg);
        std::fclose(f);
    }
}

// Engine 82 PR 1C: ScopedCspMaterializeOp context (I-MAT-CTX) + I-SEH-LATCH log sink.
static void e82_mat_ctx_enter() noexcept {
    ++t_in_composite_or_3d;
    ++t_e82_mat_bypass_composite_cache;
}
static void e82_mat_ctx_leave() noexcept {
    --t_e82_mat_bypass_composite_cache;
    --t_in_composite_or_3d;
}
static void e82_sandbox_log(const char* msg) noexcept {
    log_init(msg);
    FILE* df = nullptr;
    paths::ensure_log_dir();
    if (_wfopen_s(&df, paths::diag_log_path(), L"a") == 0 && df) {
        std::fprintf(df, "%s\n", msg);
        std::fclose(df);
    }
}

// Bug I (Issue #113): CSP's PWWindow::OnPaint drains its internal std::list<SRect> at [pw_window + 0x238].
// Raw Win32 InvalidateRect/RedrawWindow leaves that list empty, so PWWindow::OnPaint skips
// CanvasViewRenderer::Paint and blits stale pre-pan window_off straight to screen!
// Calling PWWindow::InvalidateRect (0x1A32D70) inserts `rc` into [pw_window + 0x238] AND calls
// PWOSWindow::InvalidateRect so CSP performs a genuine full-scope settle paint before DComp detaches.
static bool e82_invalidate_pw_window_seh(HWND h, const RECT* rc) noexcept {
    using PWWinInvFn = void(__fastcall*)(void* pw_win, const int32_t* rect4);
    auto fn_inv = g_sym_table.helper_fn<PWWinInvFn>("PWWindow::InvalidateRect");
    if (!fn_inv || !h) return false;
    void* const pw_win    = g_main_pw_window.load(std::memory_order_acquire);
    void* const os_win    = g_main_pw_os_window.load(std::memory_order_acquire);
    HWND  const cached_hw = g_main_pw_hwnd.load(std::memory_order_acquire);
    if (!pw_win || !os_win || cached_hw != h) return false;
    int32_t rect4[4]{};
    if (rc && rc->right > rc->left && rc->bottom > rc->top) {
        rect4[0] = rc->left; rect4[1] = rc->top; rect4[2] = rc->right; rect4[3] = rc->bottom;
    } else {
        RECT cr{};
        if (!GetClientRect(h, &cr) || cr.right <= cr.left || cr.bottom <= cr.top) return false;
        rect4[0] = cr.left; rect4[1] = cr.top; rect4[2] = cr.right; rect4[3] = cr.bottom;
    }
    bool ok = false;
    __try {
        const auto* pw_b = reinterpret_cast<const uint8_t*>(pw_win);
        const auto* os_b = reinterpret_cast<const uint8_t*>(os_win);
        if (*reinterpret_cast<void* const*>(pw_b + 0x20) == os_win &&
            *reinterpret_cast<HWND const*>(os_b + 0xD0) == h) {
            fn_inv(pw_win, rect4);
            ok = true;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    return ok;
}

static void e82_invalidate_main_window(HWND h, const RECT* rc) noexcept {
    if (!h || !IsWindow(h)) return;
    if (GetCurrentThreadId() == g_canvas_blit_tid.load(std::memory_order_relaxed)) {
        if (e82_invalidate_pw_window_seh(h, rc)) {
            return;
        }
    }
    ::InvalidateRect(h, rc, FALSE);
}

static void playback_register_timer(void* timer_ptr) {
    std::lock_guard<std::mutex> lk(g_playback_mtx);
    if (g_active_playback_timers.insert(timer_ptr).second) {
        if (g_active_playback_timers.size() == 1) {
            timeBeginPeriod(1);
        }
        g_stats.playback_starts.fetch_add(1, std::memory_order_relaxed);
        g_stats.playback_active_timers.store(static_cast<int64_t>(g_active_playback_timers.size()), std::memory_order_relaxed);
    }
}

static void playback_unregister_timer(void* timer_ptr) {
    std::lock_guard<std::mutex> lk(g_playback_mtx);
    if (g_active_playback_timers.erase(timer_ptr) > 0) {
        if (g_active_playback_timers.empty()) {
            timeEndPeriod(1);
        }
        g_stats.playback_stops.fetch_add(1, std::memory_order_relaxed);
        g_stats.playback_active_timers.store(static_cast<int64_t>(g_active_playback_timers.size()), std::memory_order_relaxed);
    }
}

static void playback_release_all() {
    std::lock_guard<std::mutex> lk(g_playback_mtx);
    if (!g_active_playback_timers.empty()) {
        g_active_playback_timers.clear();
        timeEndPeriod(1);
        g_stats.playback_active_timers.store(0, std::memory_order_relaxed);
    }
}

// ============================================================================
// ENGINE 6 + 7: Live Title-Bar Status & Instant Hotkey / INI Toggle
// ============================================================================
static const wchar_t* vk_short_name(uint32_t vk) {
    switch (vk) {
        case VK_HOME:   return L"Home";
        case VK_END:    return L"End";
        case VK_INSERT: return L"Ins";
        case VK_PRIOR:  return L"PgUp";
        case VK_NEXT:   return L"PgDn";
        case VK_PAUSE:  return L"Pause";
        case VK_F11:    return L"F11";
        case VK_F12:    return L"F12";
        default:        return L"Key";
    }
}

static void play_turbo_sound(TurboSoundId id) noexcept {
    if (!g_cfg.hotkey_beep) return;
    play_turbo_sound_async(id);
}

static bool wcs_contains_ci(const wchar_t* hay, const wchar_t* needle) {
    if (!hay || !needle || !needle[0]) return false;
    const size_t nlen = std::wcslen(needle);
    for (const wchar_t* p = hay; *p; ++p) {
        size_t i = 0;
        while (i < nlen) {
            wchar_t a = p[i];
            wchar_t b = needle[i];
            if (a >= L'A' && a <= L'Z') a = static_cast<wchar_t>(a + 32);
            if (b >= L'A' && b <= L'Z') b = static_cast<wchar_t>(b + 32);
            if (a != b) break;
            ++i;
        }
        if (i == nlen) return true;
    }
    return false;
}

struct TitleTagCtx {
    DWORD          pid;
    bool           live_on;
    bool           profiling;
    bool           show_tag;
    const wchar_t* key_name;
    HWND           matched_hwnd;
    HWND           fallback_hwnd;
    int32_t        fallback_area;
};

static void apply_title_tag_to_hwnd(HWND hwnd, const TitleTagCtx* ctx) {
    wchar_t title[512]{};
    DWORD_PTR len_res = 0;
    if (!SendMessageTimeoutW(hwnd, WM_GETTEXT, 511, reinterpret_cast<LPARAM>(title),
                             SMTO_ABORTIFHUNG, 100, &len_res)) {
        return;
    }

    g_stats.main_hwnd_seen.store(reinterpret_cast<uint64_t>(hwnd), std::memory_order_relaxed);
    if (title[0]) {
        WideCharToMultiByte(CP_UTF8, 0, title, -1, g_stats.main_title_utf8,
                            static_cast<int>(sizeof(g_stats.main_title_utf8)), nullptr, nullptr);
    }

    if (!ctx->show_tag) return;

    wchar_t base_title[512]{};
    const wchar_t* src = title;
    // Strip any previous prefix badge ("[Turbo ...] ", "[SAVED ...] ", "[SAVING...] ")
    while (src[0] == L'[' &&
           (std::wcsncmp(src, L"[Turbo", 6) == 0 ||
            std::wcsncmp(src, L"[SAVED", 6) == 0 ||
            std::wcsncmp(src, L"[SAVING", 7) == 0)) {
        if (const wchar_t* rb = std::wcschr(src, L']')) {
            src = rb + 1;
            while (*src == L' ') ++src;
        } else {
            break;
        }
    }
    wcsncpy_s(base_title, src, _TRUNCATE);
    // Also strip any legacy suffix tag (" [CSP-Turbo...")
    if (wchar_t* tag = std::wcsstr(base_title, L" [CSP-Turbo")) {
        *tag = L'\0';
    }

    // Put compact badge at the FRONT so CSP's narrow custom title bar never clips it!
    wchar_t desired[560]{};
    if (g_profile_saved_flash.load(std::memory_order_relaxed)) {
        std::swprintf(desired, 560, L"[SAVED %us!] %s", g_cfg.profile_duration_sec, base_title);
    } else if (ctx->profiling) {
        std::swprintf(desired, 560, L"[SAVING...] %s", base_title);
    } else if (ctx->live_on) {
        const uint32_t gen = g_stats.hot_reload_gen.load(std::memory_order_relaxed);
        const char* ver_a = g_active_gen_cb.version_str ? g_active_gen_cb.version_str : kTurboVersionStr;
        wchar_t ver_w[48]{};
        for (int i = 0; i < 47 && ver_a[i]; ++i) ver_w[i] = static_cast<wchar_t>(ver_a[i]);
        if (gen > 0) {
            std::swprintf(desired, 560, L"[Turbo %s #g%u] %s", ver_w, gen, base_title);
        } else {
            std::swprintf(desired, 560, L"[Turbo %s] %s", ver_w, base_title);
        }
    } else {
        std::swprintf(desired, 560, L"[Turbo OFF] %s", base_title);
    }

    if (std::wcscmp(title, desired) != 0) {
        DWORD_PTR set_res = 0;
        SendMessageTimeoutW(hwnd, WM_SETTEXT, 0, reinterpret_cast<LPARAM>(desired),
                            SMTO_ABORTIFHUNG, 100, &set_res);
        // Force CSP's custom dark title bar & DWM non-client frame to repaint immediately (no Alt-Tab needed!)
        const BOOL is_fg = (GetForegroundWindow() == hwnd) ? TRUE : FALSE;
        SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
        SendMessageTimeoutW(hwnd, WM_NCACTIVATE, static_cast<WPARAM>(is_fg), 0,
                            SMTO_ABORTIFHUNG, 80, &set_res);
        SendMessageTimeoutW(hwnd, WM_NCPAINT, 1, 0,
                            SMTO_ABORTIFHUNG, 80, &set_res);
        RedrawWindow(hwnd, nullptr, nullptr, RDW_FRAME | RDW_INVALIDATE | RDW_UPDATENOW | RDW_ALLCHILDREN);
    }
}

static BOOL CALLBACK enum_csp_windows_proc(HWND hwnd, LPARAM lparam) {
    auto* ctx = reinterpret_cast<TitleTagCtx*>(lparam);
    DWORD wpid = 0;
    const DWORD wtid = GetWindowThreadProcessId(hwnd, &wpid);
    if (wpid != ctx->pid) return TRUE;
    if (!IsWindowVisible(hwnd)) return TRUE;

    wchar_t title[512]{};
    DWORD_PTR len_res = 0;
    const bool got_text = SendMessageTimeoutW(hwnd, WM_GETTEXT, 511, reinterpret_cast<LPARAM>(title),
                                              SMTO_ABORTIFHUNG, 100, &len_res) != 0;

    if (got_text && len_res > 0 && wcs_contains_ci(title, L"clip studio paint")) {
        if (wtid != 0) g_ui_tid.store(wtid, std::memory_order_relaxed);
        ctx->matched_hwnd = hwnd;
        apply_title_tag_to_hwnd(hwnd, ctx);
        return TRUE;
    }

    // Track largest visible top-level window of CSP as fallback in case title is custom/filename-only
    RECT rc{};
    if (GetWindowRect(hwnd, &rc)) {
        const int32_t w = rc.right - rc.left;
        const int32_t h = rc.bottom - rc.top;
        const int32_t area = (w >= 400 && h >= 300) ? (w * h) : 0;
        if (area > ctx->fallback_area && GetWindow(hwnd, GW_OWNER) == nullptr) {
            ctx->fallback_area = area;
            ctx->fallback_hwnd = hwnd;
            if (wtid != 0 && g_ui_tid.load(std::memory_order_relaxed) == 0) {
                g_ui_tid.store(wtid, std::memory_order_relaxed);
            }
        }
    }
    return TRUE;
}

static void refresh_title_tag() {
    TitleTagCtx ctx{
        GetCurrentProcessId(),
        g_live_enabled.load(std::memory_order_relaxed),
        g_profile_active_ui.load(std::memory_order_relaxed) || g_profiler.is_running(),
        g_cfg.startup_title_tag,
        vk_short_name(g_cfg.toggle_vk),
        nullptr,
        nullptr,
        0
    };
    EnumWindows(&enum_csp_windows_proc, reinterpret_cast<LPARAM>(&ctx));
    if (!ctx.matched_hwnd && ctx.fallback_hwnd) {
        apply_title_tag_to_hwnd(ctx.fallback_hwnd, &ctx);
    }
}

static uint64_t get_file_mtime(const wchar_t* path) {
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(path, GetFileExInfoStandard, &fad)) return 0;
    ULARGE_INTEGER u{};
    u.LowPart  = fad.ftLastWriteTime.dwLowDateTime;
    u.HighPart = fad.ftLastWriteTime.dwHighDateTime;
    return u.QuadPart;
}

struct ProfileThreadArgs {
    uint32_t duration_sec;
    bool     reset_ini_flag;
};

static DWORD WINAPI flight_recorder_proc(LPVOID) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    g_profiler.run_flight_recorder_loop(
        g_ui_tid, g_stop_flusher, GetCurrentThreadId(), g_fast_canvas_pool.busy_flag_ptr()
    );
    return 0;
}

static DWORD WINAPI profiler_worker_proc(LPVOID param) {
    auto* args = reinterpret_cast<ProfileThreadArgs*>(param);
    const uint32_t dur = args ? args->duration_sec : 30u;
    const bool reset_ini = args ? args->reset_ini_flag : false;
    delete args;

    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    g_profile_cancel.store(false, std::memory_order_relaxed);
    g_profile_active_ui.store(true, std::memory_order_release);

    DWORD ui_tid = g_ui_tid.load(std::memory_order_relaxed);
    if (ui_tid == 0) {
        refresh_title_tag();
        ui_tid = g_ui_tid.load(std::memory_order_relaxed);
    }

    // Save BOTH a unique timestamped log (never overwrites!) AND csp_hotspot_profile.log!
    SYSTEMTIME st{};
    GetLocalTime(&st);
    paths::ensure_log_dir();
    wchar_t ts_path[MAX_PATH]{};
    std::swprintf(ts_path, MAX_PATH, L"%ls\\csp_hotspot_profile_%02u%02u%02u.log",
                  paths::log_dir(), st.wHour, st.wMinute, st.wSecond);

    uint64_t samples = 0;
    if (g_cfg.profile_ring_enabled && g_profiler.is_flight_recorder_active()) {
        // Instant Replay: dump trailing `dur` seconds (default 30s) immediately (<10ms)!
        samples = g_profiler.dump_last_seconds(ts_path, dur, ui_tid, g_exe_base);
    } else {
        // Legacy forward-window capture fallback if flight recorder disabled in INI
        play_turbo_sound(TurboSoundId::ProfileStart);
        refresh_title_tag();
        samples = g_profiler.run_capture(
            ts_path,
            dur,
            ui_tid,
            GetCurrentThreadId(),
            g_stop_flusher,
            g_profile_cancel,
            g_exe_base
        );
    }

    CopyFileW(ts_path, paths::profile_path(), FALSE);

    g_profile_active_ui.store(false, std::memory_order_release);
    g_stats.last_profile_samples.store(samples, std::memory_order_relaxed);
    if (reset_ini) {
        WritePrivateProfileStringW(L"csp_turbo", L"profile_hotspots", L"0", resolve_ini_path());
    }
    play_turbo_sound(TurboSoundId::ProfileSaved);
    g_profile_saved_flash.store(true, std::memory_order_release);
    refresh_title_tag();
    if (g_cfg.enable_stats) {
        write_stats_snapshot(paths::stats_path(), g_stats, g_active_gen_cb.version_str ? g_active_gen_cb.version_str : kTurboVersionStr);
    }
    Sleep(1500);
    g_profile_saved_flash.store(false, std::memory_order_release);
    refresh_title_tag();
    return 0;
}

static void trigger_hotspot_profile(uint32_t duration_sec, bool reset_ini_flag) {
    if (g_profile_active_ui.load(std::memory_order_acquire) || g_profiler.is_running()) return;
    auto* args = new ProfileThreadArgs{ duration_sec, reset_ini_flag };
    HANDLE h = CreateThread(nullptr, 0, profiler_worker_proc, args, 0, nullptr);
    if (h) {
        CloseHandle(h);
    } else {
        delete args;
    }
}

static bool is_csp_foreground() {
    HWND fg = GetForegroundWindow();
    if (!fg) return false;
    DWORD fg_pid = 0;
    GetWindowThreadProcessId(fg, &fg_pid);
    return fg_pid == GetCurrentProcessId();
}

static HWND resolve_csp_owner_hwnd() noexcept;

// Per-generation Stock Mode UI sync state (ZERO ABI impact on HotReloadHostContext!)
static uint32_t g_stock_hidden_palettes_mask = 0u; // bit0=Studio, bit1=MyActions, bit2=History, bit3=Redo
static bool     g_applied_ui_live_state      = true;
static uint64_t g_applied_ui_toggle_count    = 0ULL;

static void sync_all_ui_features_for_state_on_ui_thread(bool live_on, bool preserve_forced_toggle_hud) noexcept {
    g_applied_ui_live_state   = live_on;
    g_applied_ui_toggle_count = g_stats.toggle_count.load(std::memory_order_acquire);

    // 1. Keep Window -> CSP Turbo panel visible & synced with live g_cfg.enabled
    g_features_panel.sync_from_live_cfg();

    // 2. Running File History enablement tracks cfg.enabled && feature_file_history
    g_file_history.update_config(g_cfg);

    // 3. Command Bar Groups: revert to Stock/Default group + relayout x=0 + erase pill (or restore on ON)
    g_cmdbar_groups.on_settings_changed(current_cmdbar_groups_cfg());

    // 4. All native overlay controls
    const bool eff_on = live_on && g_cfg.enabled;
    g_temp_loop.on_settings_changed(eff_on && g_cfg_ext.feature_temp_loop);
    e83_sync_settings();
    g_brush_size_lock.on_settings_changed(eff_on && g_cfg_ext.exp_brush_size_lock);
    g_vertical_panel_dock.on_settings_changed(eff_on && g_cfg_ext.exp_vertical_panel_dock);
    empty_eye_on_settings_changed();
    g_smart_fill.on_settings_changed(
        eff_on && g_cfg.feature_smart_fill && g_cfg_ext.exp_smart_fill_retro_unfill,
        g_cfg_ext.smart_fill_gap_suggestions != 0u
    );
    g_gpu_playback.configure(
        eff_on && g_cfg_ext.exp_gpu_playback,
        g_cfg_ext.gpu_playback_vram_mb,
        g_cfg_ext.gpu_playback_first_frame_ms,
        g_d3d11_presenter,
        g_cfg_ext.gpu_playback_feature_mask,
        g_cfg_ext.gpu_playback_lut_vram_mb,
        g_cfg_ext.gpu_playback_mat_budget_ms
    );

    if (!eff_on || !g_cfg_ext.exp_shift_line_pressure) {
        shift_line_pressure_engine().cancel_deferred();
    }

    if (!live_on) {
        g_tool_vdata_resolver.clear_cache();
        g_modkey_tool_mgr.store(nullptr, std::memory_order_release);
        g_gpu_bicubic.reset_caches();
        g_smart_fill.commit_and_clear_session(true); // invalidate=true so leak rings vanish immediately!
        g_layer_select_popup.hide_now(g_ui_tid.load(std::memory_order_relaxed));
        g_playback_scrub.on_stock_mode_enter(preserve_forced_toggle_hud);
        if (g_active_gen_cb.on_cancel_smooth) g_active_gen_cb.on_cancel_smooth();
        else g_smooth_viewport.cancel_on_ui_thread();

        // Hide custom docked feature palettes (preserve visibility mask to restore on Turbo ON).
        // Window -> CSP Turbo (g_features_panel) stays visible so the user can re-enable Turbo!
        uint32_t mask = g_expanded_actions.hide_windows_for_stock_mode(); // bits 0..1
        if (g_file_history.is_history_palette_visible()) {
            mask |= 4u;
            g_file_history.hide_history_palette();
        }
        if (g_redo_recovery.is_palette_visible()) {
            mask |= 8u;
        }
        g_redo_recovery.hide_for_stock_mode(); // always clears Redo HUD pill too!
        if (mask != 0u) {
            g_stock_hidden_palettes_mask |= mask;
        }
    } else if (g_stock_hidden_palettes_mask != 0u) {
        const uint32_t mask = g_stock_hidden_palettes_mask;
        g_stock_hidden_palettes_mask = 0u;
        HWND owner = resolve_csp_owner_hwnd();
        g_expanded_actions.restore_windows_from_stock_mode(mask & 3u, owner);
        if ((mask & 4u) != 0u && g_cfg.feature_file_history) {
            g_file_history.open_history_browser(owner);
        }
        if ((mask & 8u) != 0u && g_cfg_ext.feature_redo_recovery) {
            g_redo_recovery.show_native_palette(owner, &g_cfg_ext);
        }
    }
}

static void apply_live_toggle(bool new_state, bool from_hotkey = false) {
    g_cfg.enabled = new_state;
    g_live_enabled.store(new_state, std::memory_order_release);
    g_stats.live_enabled.store(new_state, std::memory_order_relaxed);
    g_stats.toggle_count.fetch_add(1, std::memory_order_release);
    g_comp_cache.clear();
    g_render3d_cache.clear();
    if (g_active_gen_cb.on_clear_caches) g_active_gen_cb.on_clear_caches();
    g_stats.comp_cache_bytes.store(0, std::memory_order_relaxed);
    g_stats.comp_cache_entries.store(0, std::memory_order_relaxed);
    g_stats.render3d_cache_bytes.store(0, std::memory_order_relaxed);
    g_stats.render3d_cache_entries.store(0, std::memory_order_relaxed);
    const DWORD cur_tid = GetCurrentThreadId();
    const DWORD ui_tid  = g_ui_tid.load(std::memory_order_relaxed);
    const bool on_ui_thread = (ui_tid != 0 && cur_tid == ui_tid) ||
                              (cur_tid == g_canvas_blit_tid.load(std::memory_order_relaxed));
    if (!new_state) {
        if (cur_tid == g_canvas_blit_tid.load(std::memory_order_relaxed)) {
            // P0-3 teardown order: TimelineGpu.shutdown -> GpuPlayback.release_all -> CompositionHost.unmount_all
            // -> presenter.shutdown
            g_timeline_gpu.shutdown();
            g_gpu_playback.release_all(g_d3d11_presenter, true);
            g_composition_host.unmount_all(false);
        }
        if (HWND dh = g_d3d11_presenter.active_hwnd()) {
            if (cur_tid == g_canvas_blit_tid.load(std::memory_order_relaxed)) {
                g_d3d11_presenter.shutdown(true);
            } else if (IsWindow(dh)) {
                InvalidateRect(dh, nullptr, FALSE);
            }
        }
        g_slab_pool.drain();
        g_stats.slab_pool_bytes.store(0, std::memory_order_relaxed);
        playback_release_all();
        fg_timer_set(false);
        g_fast_canvas_pool.set_brush_warm(false);
    }
    if (on_ui_thread) {
        sync_all_ui_features_for_state_on_ui_thread(new_state, from_hotkey);
    } else {
        // Off-UI-thread toggle (e.g. Gen 0 stats_flusher_proc INI reload): wake active Gen N UI thread!
        HWND mh = g_ui_panel_msg_hwnd.load(std::memory_order_acquire);
        if (mh && IsWindow(mh)) {
            if (!new_state) PostMessageW(mh, SmoothViewportEngine::kMsgSmoothTick, 0, 0);
            PostMessageW(mh, WM_NULL, 0, 0);
        }
        HWND ch = reinterpret_cast<HWND>(g_canvas_last_blit_hwnd.load(std::memory_order_relaxed));
        if (ch && IsWindow(ch)) PostMessageW(ch, WM_NULL, 0, 0);
    }
    if (from_hotkey) {
        play_turbo_sound(new_state ? TurboSoundId::Activate : TurboSoundId::Deactivate);
    }
    refresh_title_tag();
    if (g_cfg.enable_stats) {
        write_stats_snapshot(paths::stats_path(), g_stats, g_active_gen_cb.version_str ? g_active_gen_cb.version_str : kTurboVersionStr);
    }
}

static void reload_runtime_config_if_changed(uint64_t& last_mtime) {
    const wchar_t* ini_path = resolve_ini_path();
    const uint64_t cur = get_file_mtime(ini_path);
    if (cur == 0 || cur == last_mtime) return;
    last_mtime = cur;

    const TurboConfig fresh = load_config(ini_path);
    const bool prev_ini_enabled = g_cfg.enabled;

    g_cfg.enabled                  = fresh.enabled;
    g_cfg.accel_normal             = fresh.accel_normal;
    g_cfg.accel_layer_color        = fresh.accel_layer_color;
    g_cfg.accel_grayscale          = fresh.accel_grayscale;
    g_cfg.accel_copy_mode30        = fresh.accel_copy_mode30;
    g_cfg.accel_zoomout            = fresh.accel_zoomout;
    g_cfg.accel_alpha_only         = fresh.accel_alpha_only;
    g_cfg.accel_multiply           = fresh.accel_multiply;
    g_cfg.accel_template_modes     = fresh.accel_template_modes;
    g_cfg.accel_swap_lz4           = fresh.accel_swap_lz4;
    g_cfg.accel_timeline_timer     = fresh.accel_timeline_timer;
    g_cfg.playback_timer_ms        = fresh.playback_timer_ms;
    g_cfg.accel_ui_d2d_cache       = fresh.accel_ui_d2d_cache;
    g_cfg.accel_sqlite_turbo       = fresh.accel_sqlite_turbo;
    g_cfg.accel_dyncast_cache      = fresh.accel_dyncast_cache;
    g_cfg.accel_viewport_bilinear  = fresh.accel_viewport_bilinear;
    g_cfg.accel_gdi_text_cache     = fresh.accel_gdi_text_cache;
    g_cfg.accel_gdi_measure_cache  = fresh.accel_gdi_measure_cache;
    g_cfg.accel_win32_ui_guards    = fresh.accel_win32_ui_guards;
    g_cfg.accel_descendant_dfs     = fresh.accel_descendant_dfs;
    g_cfg.accel_parallel_for       = fresh.accel_parallel_for;
    g_cfg.parallel_for_threads     = fresh.parallel_for_threads;
    const bool prev_comp_cache     = g_cfg.accel_composite_cache;
    g_cfg.accel_composite_cache    = fresh.accel_composite_cache;
    g_cfg.composite_cache_lz4      = fresh.composite_cache_lz4;
    if (fresh.composite_cache_mb != g_cfg.composite_cache_mb) {
        g_cfg.composite_cache_mb = fresh.composite_cache_mb;
        g_comp_cache.set_budget_mb(fresh.composite_cache_mb);
    }
    if (prev_comp_cache && !fresh.accel_composite_cache) {
        g_comp_cache.clear();
        g_render3d_cache.clear();
        g_stats.comp_cache_bytes.store(0, std::memory_order_relaxed);
        g_stats.comp_cache_entries.store(0, std::memory_order_relaxed);
        g_stats.render3d_cache_bytes.store(0, std::memory_order_relaxed);
        g_stats.render3d_cache_entries.store(0, std::memory_order_relaxed);
    }
    g_cfg.sqlite_tool_wal          = fresh.sqlite_tool_wal;
    g_cfg.accel_line_alpha_zero    = fresh.accel_line_alpha_zero;
    g_cfg.accel_screen_blit_batch  = fresh.accel_screen_blit_batch;
    g_cfg.playback_vsync           = fresh.playback_vsync;
    g_cfg.playback_vsync_min_px    = fresh.playback_vsync_min_px;
    g_cfg.playback_vsync_coalesce_ms = fresh.playback_vsync_coalesce_ms;
    g_cfg.playback_vsync_guard_ms  = fresh.playback_vsync_guard_ms;
    g_cfg.accel_bilinear4_helper   = fresh.accel_bilinear4_helper;
    g_cfg.accel_sqlite_winaccess    = fresh.accel_sqlite_winaccess;
    g_cfg.sqlite_winaccess_ttl_ms   = fresh.sqlite_winaccess_ttl_ms;
    g_cfg.accel_invalidate_coalesce = fresh.accel_invalidate_coalesce;
    g_cfg.invalidate_burst_thresh   = fresh.invalidate_burst_thresh;
    g_cfg.invalidate_window_ms      = fresh.invalidate_window_ms;
    g_cfg.accel_tooltip_storm_guard = fresh.accel_tooltip_storm_guard;
    g_cfg.tooltip_max_per_window    = fresh.tooltip_max_per_window;
    g_cfg.tooltip_burst_limit_100ms = fresh.tooltip_burst_limit_100ms;
    g_cfg.accel_pref_cache          = fresh.accel_pref_cache;
    g_cfg.pref_cache_ttl_ms         = fresh.pref_cache_ttl_ms;
    g_cfg.accel_schema_cache        = fresh.accel_schema_cache;
    g_cfg.accel_symbol_id           = fresh.accel_symbol_id;
    g_cfg.accel_find_layer_item     = fresh.accel_find_layer_item;
    g_cfg.accel_spinlock_ttas       = fresh.accel_spinlock_ttas;
    g_cfg.spinlock_pause_spins      = fresh.spinlock_pause_spins;
    g_cfg.accel_direct_renderer     = fresh.accel_direct_renderer;
    g_cfg.accel_viewport_nearest    = fresh.accel_viewport_nearest;
    const bool prev_slab_pool       = g_cfg.accel_tile_slab_pool;
    g_cfg.accel_tile_slab_pool      = fresh.accel_tile_slab_pool;
    if (fresh.tile_slab_pool_mb != g_cfg.tile_slab_pool_mb) {
        g_cfg.tile_slab_pool_mb = fresh.tile_slab_pool_mb;
        g_slab_pool.set_budget_mb(fresh.tile_slab_pool_mb);
    }
    if (prev_slab_pool && !fresh.accel_tile_slab_pool) {
        g_slab_pool.drain();
        g_stats.slab_pool_bytes.store(0, std::memory_order_relaxed);
    }
    g_cfg.feature_turbo_prefs_ui     = fresh.feature_turbo_prefs_ui;
    g_cfg.feature_auto_tool_switch   = fresh.feature_auto_tool_switch;
    g_cfg.auto_tool_switch_mode      = fresh.auto_tool_switch_mode;
    g_cfg.feature_smart_fill         = fresh.feature_smart_fill;
    g_cfg.smart_fill_mode            = fresh.smart_fill_mode;
    g_cfg.smart_fill_gap             = fresh.smart_fill_gap;
    g_cfg.smart_fill_use_csp_sliders = fresh.smart_fill_use_csp_sliders;
    g_cfg.feature_file_history               = fresh.feature_file_history;
    g_cfg.history_debounce_ms                = fresh.history_debounce_ms;
    g_cfg.history_checkpoint_idle_sec        = fresh.history_checkpoint_idle_sec;
    g_cfg.history_budget_mb                  = fresh.history_budget_mb;
    g_cfg.history_retention_days             = fresh.history_retention_days;
    g_cfg.history_atomic_save                = fresh.history_atomic_save;
    g_cfg.history_crash_prompt               = fresh.history_crash_prompt;
    g_cfg.history_replace_stock_autorecovery = fresh.history_replace_stock_autorecovery;
    g_file_history.update_config(g_cfg);
    g_cfg.accel_fast_inflate         = fresh.accel_fast_inflate;
    g_cfg.accel_avx2_adler32         = fresh.accel_avx2_adler32;
    g_cfg.accel_seq_file_io          = fresh.accel_seq_file_io;
    g_cfg.accel_startup_font_skip    = fresh.accel_startup_font_skip;
    g_cfg.accel_startup_prefetch     = fresh.accel_startup_prefetch;
    g_cfg.accel_gl_state_shadow      = fresh.accel_gl_state_shadow;
    g_cfg.accel_gl_readpixels_flush  = fresh.accel_gl_readpixels_flush;
    g_cfg.accel_gl_unpremul_avx2     = fresh.accel_gl_unpremul_avx2;
    g_cfg.accel_3d_macro_tile        = fresh.accel_3d_macro_tile;
    g_cfg.macro_tile_3d_max_dim      = fresh.macro_tile_3d_max_dim;
    g_cfg.accel_extchunk_cache       = fresh.accel_extchunk_cache;
    g_cfg.accel_area_resample        = fresh.accel_area_resample;
    g_cfg.accel_toolopt_coalesce     = fresh.accel_toolopt_coalesce;
    g_cfg.accel_ancestor_flag_walk   = fresh.accel_ancestor_flag_walk;
    g_cfg.accel_bounds_scan_avx2     = fresh.accel_bounds_scan_avx2;
    g_cfg.accel_uniform_tile_avx2    = fresh.accel_uniform_tile_avx2;
    g_cfg.accel_ui_tree_visible      = fresh.accel_ui_tree_visible;
    g_cfg.accel_alpha_only_to_rgb    = fresh.accel_alpha_only_to_rgb;
    g_cfg.features_panel_dock        = fresh.features_panel_dock;
    g_cfg.features_panel_width       = fresh.features_panel_width;
    g_cfg.features_panel_open_on_start = fresh.features_panel_open_on_start;
    g_cfg.features_panel_vk          = fresh.features_panel_vk;
    g_cfg.smooth_zoom_rotate         = fresh.smooth_zoom_rotate;
    g_cfg.smooth_zoom_speed          = fresh.smooth_zoom_speed;
    g_cfg.rotate_from_drag_start     = fresh.rotate_from_drag_start;
#ifdef CSP_TURBO_SINGLE_DLL
    g_cfg.auto_hot_reload            = false;
#else
    g_cfg.auto_hot_reload            = fresh.auto_hot_reload;
#endif
    const bool prev_pan_cache        = g_cfg.exp_panning_folder_cache;
    const bool prev_r3d_cache        = g_cfg_ext.exp_render3d_tile_cache;
    const bool prev_tl_ui_turbo      = g_cfg_ext.exp_timeline_ui_turbo;
    g_cfg.exp_panning_folder_cache   = fresh.exp_panning_folder_cache;
    g_cfg.exp_mark_rect_dirty_fast   = fresh.exp_mark_rect_dirty_fast;
    g_cfg.feature_playback_scrub     = fresh.feature_playback_scrub;
    g_cfg.playback_scrub_mode        = fresh.playback_scrub_mode;
    g_cfg.playback_scrub_kf_kind     = fresh.playback_scrub_kf_kind;
    g_cfg.playback_scrub_trigger     = fresh.playback_scrub_trigger;
    g_cfg.playback_scrub_quick_switch = fresh.playback_scrub_quick_switch;
    g_cfg.playback_scrub_on_release  = fresh.playback_scrub_on_release;
    g_cfg.playback_scrub_edge        = fresh.playback_scrub_edge;
    g_cfg.playback_scrub_px_per_step = fresh.playback_scrub_px_per_step;
    g_cfg.playback_scrub_hud         = fresh.playback_scrub_hud;
    g_cfg.playback_scrub_mute_audio  = fresh.playback_scrub_mute_audio;
    g_cfg.playback_scrub_invert      = fresh.playback_scrub_invert;
    g_cfg_ext                        = load_config_ext(ini_path);
    g_smart_fill.on_settings_changed(
        g_live_enabled.load(std::memory_order_relaxed) && g_cfg.enabled &&
            g_cfg.feature_smart_fill && g_cfg_ext.exp_smart_fill_retro_unfill,
        g_cfg_ext.smart_fill_gap_suggestions != 0u
    );
    if (prev_tl_ui_turbo != g_cfg_ext.exp_timeline_ui_turbo) {
        g_tl_ui_turbo.reset_tracking();
    }
    if (prev_pan_cache != g_cfg.exp_panning_folder_cache) {
        g_comp_cache.clear();
        if (g_active_gen_cb.on_clear_caches) g_active_gen_cb.on_clear_caches();
        g_stats.comp_cache_bytes.store(0, std::memory_order_relaxed);
        g_stats.comp_cache_entries.store(0, std::memory_order_relaxed);
    }
    if (prev_r3d_cache != g_cfg_ext.exp_render3d_tile_cache || !g_cfg_ext.exp_render3d_tile_cache) {
        g_render3d_cache.clear();
    }
    GlStateShadowTurbo::update_config(
        fresh.accel_gl_state_shadow, fresh.accel_gl_readpixels_flush, fresh.enable_stats
    );
    g_cfg.profile_ring_enabled     = fresh.profile_ring_enabled;
    g_cfg.profile_auto_write       = fresh.profile_auto_write;
    g_cfg.profile_ring_interval_ms = fresh.profile_ring_interval_ms;
    g_profiler.set_recorder_enabled(fresh.profile_ring_enabled);
    g_profiler.set_auto_write_enabled(fresh.profile_auto_write);
    g_profiler.set_recorder_interval_ms(fresh.profile_ring_interval_ms);
    g_cfg.startup_title_tag        = fresh.startup_title_tag;
    g_cfg.hotkey_beep              = fresh.hotkey_beep;
    g_cfg.enable_hotkey_toggle     = fresh.enable_hotkey_toggle;
    g_cfg.toggle_vk                = 0; // Disarmed permanently: UI-thread turbo_toggle_hotkey owns Ctrl+Alt+Home (prevents Gen-0 double-toggle!)
    g_cfg.profile_vk               = fresh.profile_vk;
    g_cfg.profile_duration_sec     = fresh.profile_duration_sec;
    g_cfg.mt_min_pixels            = fresh.mt_min_pixels;
    g_cfg.enable_stats             = fresh.enable_stats;
    g_cfg.stats_flush_interval_sec = fresh.stats_flush_interval_sec;

    if (fresh.enabled != prev_ini_enabled) {
        apply_live_toggle(fresh.enabled, false);
    } else {
        refresh_title_tag();
    }

    if (fresh.profile_hotspots && !g_profiler.is_running()) {
        trigger_hotspot_profile(fresh.profile_duration_sec, true);
    }
}

static constexpr UINT kMsgFeaturesPanelAction = WM_APP + 0x55;
static constexpr UINT kMsgHotReload           = WM_APP + 0x56;
static constexpr UINT kMsgEmptyEyeRecheck     = WM_APP + 0x7A;

struct PendingHotReload {
    HMODULE             mod = nullptr;
    CspTurboHotAttachFn fn_attach = nullptr;
    uint32_t            gen = 0;
    uint64_t            size_bytes = 0;
    char                sha256_hex[65]{};
    wchar_t             shadow_path[MAX_PATH]{};
};

static void request_hot_reload_from_ui() {
    g_hot_reload_requested.store(true, std::memory_order_release);
}

static bool stage_and_post_hot_reload(bool manual_trigger) {
    if (g_hot_reload_in_flight.exchange(true, std::memory_order_acq_rel)) {
        return false;
    }

    // Respect the same permanent kill switch as loader_shim.cpp
    if (GetFileAttributesW(hot_reload_sec::kill_switch()) != INVALID_FILE_ATTRIBUTES) {
        hot_reload_sec::log_hot_reload_event("DISABLED_KILL_SWITCH", g_next_hot_gen, 0, "-", hot_reload_sec::core_src_path());
        g_hot_reload_in_flight.store(false, std::memory_order_release);
        return false;
    }

    HWND mh = g_ui_panel_msg_hwnd.load(std::memory_order_acquire);
    if (!mh || !IsWindow(mh)) {
        g_hot_reload_in_flight.store(false, std::memory_order_release);
        return false;
    }

    // Check file hash first when auto-watching so untouched copies don't spawn redundant gens
    uint64_t peek_size = 0;
    char peek_sha[65]{};
    if (!hot_reload_sec::hash_file_only(hot_reload_sec::core_src_path(), &peek_size, peek_sha)) {
        g_hot_reload_in_flight.store(false, std::memory_order_release);
        return false;
    }
    if (!manual_trigger && g_loaded_core_sha256[0] != '\0' && std::strcmp(peek_sha, g_loaded_core_sha256) == 0) {
        g_hot_reload_in_flight.store(false, std::memory_order_release);
        return false;
    }

    CreateDirectoryW(hot_reload_sec::shadow_dir(), nullptr);
    const uint32_t gen = g_next_hot_gen;
    wchar_t shadow_path[MAX_PATH]{};
    std::swprintf(shadow_path, MAX_PATH, L"%s\\CSP-Turbo-Core_%lu_gen%u.dll",
                  hot_reload_sec::shadow_dir(), static_cast<unsigned long>(GetCurrentProcessId()), gen);

    uint64_t fsize = 0;
    char sha[65]{};
    if (!hot_reload_sec::hash_and_shadow_copy(hot_reload_sec::core_src_path(), shadow_path, &fsize, sha)) {
        hot_reload_sec::log_hot_reload_event("SHADOW_COPY_FAILED", gen, 0, "-", shadow_path, GetLastError());
        g_hot_reload_in_flight.store(false, std::memory_order_release);
        return false;
    }
    if (!hot_reload_sec::verify_no_reparse_points(shadow_path, true)) {
        DeleteFileW(shadow_path);
        hot_reload_sec::log_hot_reload_event("REJECTED_SHADOW_REPARSE", gen, fsize, sha, shadow_path);
        g_hot_reload_in_flight.store(false, std::memory_order_release);
        return false;
    }

    HMODULE hMod = LoadLibraryExW(
        shadow_path, nullptr,
        LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32
    );
    if (!hMod) {
        const DWORD err = GetLastError();
        DeleteFileW(shadow_path);
        hot_reload_sec::log_hot_reload_event("LOAD_FAILED", gen, fsize, sha, shadow_path, err);
        g_hot_reload_in_flight.store(false, std::memory_order_release);
        return false;
    }

    auto fn_attach = reinterpret_cast<CspTurboHotAttachFn>(GetProcAddress(hMod, "CspTurboHotAttach"));
    if (!fn_attach) {
        hot_reload_sec::log_hot_reload_event("MISSING_HOT_ATTACH_EXPORT", gen, fsize, sha, shadow_path);
        FreeLibrary(hMod);
        DeleteFileW(shadow_path);
        g_hot_reload_in_flight.store(false, std::memory_order_release);
        return false;
    }

    ++g_next_hot_gen;
    auto* pending = new PendingHotReload{};
    pending->mod        = hMod;
    pending->fn_attach  = fn_attach;
    pending->gen        = gen;
    pending->size_bytes = fsize;
    std::memcpy(pending->sha256_hex, sha, 65);
    wcsncpy_s(pending->shadow_path, shadow_path, _TRUNCATE);

    if (!PostMessageW(mh, kMsgHotReload, 0, reinterpret_cast<LPARAM>(pending))) {
        delete pending;
        g_hot_reload_in_flight.store(false, std::memory_order_release);
        return false;
    }
    return true;
}

static void request_features_panel_action(int action) noexcept {
    g_pending_panel_action.store(action, std::memory_order_release);
    HWND mh = g_ui_panel_msg_hwnd.load(std::memory_order_acquire);
    if (mh && IsWindow(mh)) {
        PostMessageW(mh, kMsgFeaturesPanelAction, static_cast<WPARAM>(action), 0);
    }
}

static DWORD WINAPI stats_flusher_proc(LPVOID) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
    uint64_t last_ini_mtime = get_file_mtime(resolve_ini_path());
    uint64_t last_dll_mtime = get_file_mtime(hot_reload_sec::core_src_path());
    uint64_t pending_dll_mtime = 0;
    uint64_t pending_dll_seen_ms = 0;

    bool toggle_was_down  = false;
    bool profile_was_down = false;
    bool panel_was_down   = false;
    bool reload_was_down  = false;
    bool auto_opened_panel = false;

    uint64_t last_title_ms       = 0;
    uint64_t last_ini_ms         = 0;
    uint64_t last_dll_ms         = 0;
    uint64_t last_stats_ms       = 0;
    uint64_t last_idle_check_ms  = 0;
    uint64_t last_stats_sig      = 0;
    bool     posted_idle_reclaim = false;

    while (!g_stop_flusher.load(std::memory_order_relaxed)) {
        const bool is_fg = is_csp_foreground();
        const bool hud_active = g_playback_scrub.is_hud_visible(nullptr, g_cfg, g_cfg_ext);
        // Adaptive sleep: 50ms only while HUD pill expires, 100ms foreground idle, 500ms backgrounded (10x fewer wakeups!)
        Sleep(hud_active ? 50u : (is_fg ? 100u : 500u));
        const uint64_t now = GetTickCount64();

        if (!auto_opened_panel && g_cfg.features_panel_open_on_start &&
            !g_features_panel.is_native_registered() &&
            g_stats.main_hwnd_seen.load(std::memory_order_relaxed) != 0) {
            auto_opened_panel = true;
            request_features_panel_action(2); // show on UI thread
        }

        if (g_cfg.enable_hotkey_toggle && is_fg) {
            const bool ctrl_down   = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
            const bool alt_down    = (GetAsyncKeyState(VK_MENU)    & 0x8000) != 0;
            const bool tog_down    = (g_cfg.toggle_vk != 0) && ctrl_down && alt_down && ((GetAsyncKeyState(static_cast<int>(g_cfg.toggle_vk)) & 0x8000) != 0);
            const bool prof_down   = ctrl_down && alt_down && ((GetAsyncKeyState(static_cast<int>(g_cfg.profile_vk)) & 0x8000) != 0);
            const bool panel_down  = ctrl_down && alt_down && ((GetAsyncKeyState(static_cast<int>(g_cfg.features_panel_vk)) & 0x8000) != 0);
            const bool reload_down = ctrl_down && alt_down && ((GetAsyncKeyState('R') & 0x8000) != 0);

            if (tog_down && !toggle_was_down) {
                const bool next_state = !g_live_enabled.load(std::memory_order_relaxed);
                apply_live_toggle(next_state, true);
            }
            toggle_was_down = tog_down;

#ifndef CSP_TURBO_SINGLE_DLL
            if (prof_down && !profile_was_down) {
                if (g_profiler.is_running()) {
                    g_profile_cancel.store(true, std::memory_order_relaxed);
                } else {
                    trigger_hotspot_profile(g_cfg.profile_duration_sec, false);
                }
            }
            profile_was_down = prof_down;
#else
            (void)prof_down;
            (void)profile_was_down;
#endif

            if (panel_down && !panel_was_down) {
                play_turbo_sound(TurboSoundId::PanelToggle);
                request_features_panel_action(1); // toggle live dockable features panel on UI thread
            }
            panel_was_down = panel_down;

#ifndef CSP_TURBO_SINGLE_DLL
            if (reload_down && !reload_was_down) {
                g_hot_reload_requested.store(true, std::memory_order_release);
            }
            reload_was_down = reload_down;
#else
            (void)reload_down;
            (void)reload_was_down;
#endif
        } else {
            toggle_was_down  = false;
            profile_was_down = false;
            panel_was_down   = false;
            reload_was_down  = false;
        }

#ifndef CSP_TURBO_SINGLE_DLL
        // Manual hot-reload request (Ctrl+Alt+R or CSP Turbo panel button)
        if (g_hot_reload_requested.exchange(false, std::memory_order_acq_rel)) {
            const uint64_t cur_dll = get_file_mtime(hot_reload_sec::core_src_path());
            if (cur_dll != 0) last_dll_mtime = cur_dll;
            pending_dll_mtime = 0;
            stage_and_post_hot_reload(true);
        } else if (g_cfg.auto_hot_reload && !g_hot_reload_in_flight.load(std::memory_order_acquire) &&
                   (now - last_dll_ms >= 1500ULL)) {
            last_dll_ms = now;
            const uint64_t cur_dll = get_file_mtime(hot_reload_sec::core_src_path());
            if (cur_dll != 0 && cur_dll != last_dll_mtime) {
                if (pending_dll_mtime != cur_dll) {
                    // First sighting of a new build: wait 600ms to confirm link finished!
                    pending_dll_mtime   = cur_dll;
                    pending_dll_seen_ms = now;
                } else if (now - pending_dll_seen_ms >= 600ULL) {
                    // Only stamp last_dll_mtime if staging actually succeeded or SHA already matched;
                    // a transient sharing violation while the linker/AV holds the DLL will retry cleanly.
                    uint64_t p_sz = 0;
                    char p_sha[65]{};
                    const bool same_sha = hot_reload_sec::hash_file_only(hot_reload_sec::core_src_path(), &p_sz, p_sha) &&
                                          g_loaded_core_sha256[0] != '\0' &&
                                          std::strcmp(p_sha, g_loaded_core_sha256) == 0;
                    if (same_sha || stage_and_post_hot_reload(false)) {
                        last_dll_mtime = cur_dll;
                    }
                    pending_dll_mtime = 0;
                }
            }
        }
#else
        (void)last_dll_mtime;
        (void)pending_dll_mtime;
        (void)pending_dll_seen_ms;
        (void)last_dll_ms;
#endif

        // v3.7.54: Always poll brief HUD pill expiry even when CSP is idle or Turbo is OFF,
        // so "CSP-Turbo: ON / OFF" pills erase cleanly after 1.4s without moving the CSP window!
        g_playback_scrub.poll_hud_expiry(
            reinterpret_cast<HWND>(g_canvas_last_blit_hwnd.load(std::memory_order_relaxed)),
            now,
            false
        );

        const uint64_t ini_interval_ms = is_fg ? 1000ULL : 2500ULL;
        if (now - last_ini_ms >= ini_interval_ms) {
            last_ini_ms = now;
            reload_runtime_config_if_changed(last_ini_mtime);
        }

        if (now - last_title_ms >= 2000ULL) {
            last_title_ms = now;
            refresh_title_tag();
        }

        // Periodic idle resource housekeeping (every 3s): release 1ms kernel timer when idle >3s,
        // reclaim idle Engine 81c VRAM (60s), drain idle VirtualTileSlabPool (60s), and wake active
        // Gen UI thread once after 45s idle so Engine 82 frees its 1-2 GB VRAM even with zero mouse input!
        if (now - last_idle_check_ms >= 3000ULL) {
            last_idle_check_ms = now;
            fg_timer_refresh_throttled(false);
            const bool mp = g_mem_pressure.under_pressure();
            g_gpu_bicubic.maybe_reclaim_idle_vram(now, mp);
            const uint64_t last_act = g_last_interactive_ms.load(std::memory_order_relaxed);
            const bool idle_45s = (last_act == 0ULL) || (now >= last_act && (now - last_act) >= 45000ULL);
            const bool idle_60s = (last_act == 0ULL) || (now >= last_act && (now - last_act) >= 60000ULL);
            if (!idle_45s) {
                posted_idle_reclaim = false;
            } else if (!posted_idle_reclaim) {
                posted_idle_reclaim = true;
                HWND mh = g_ui_panel_msg_hwnd.load(std::memory_order_acquire);
                if (mh && IsWindow(mh)) {
                    PostMessageW(mh, SmoothViewportEngine::kMsgSmoothTick, 0, 0);
                }
            }
            if (idle_60s && g_slab_pool.cached_bytes() > (32ULL * 1024ULL * 1024ULL)) {
                if (g_mem_pressure.try_begin_drain()) {
                    g_slab_pool.drain();
                    g_stats.slab_pool_bytes.store(g_slab_pool.cached_bytes(), std::memory_order_relaxed);
                    g_mem_pressure.end_drain();
                }
            }
        }

        const uint64_t flush_ms = static_cast<uint64_t>(g_cfg.stats_flush_interval_sec > 0 ? g_cfg.stats_flush_interval_sec : 10u) * 1000ULL;
        if (g_cfg.enable_stats && (now - last_stats_ms >= flush_ms)) {
            last_stats_ms = now;
            // Skip redundant SSD rewrites while idle if counters have not changed!
            const uint64_t sig =
                g_stats.total_calls.load(std::memory_order_relaxed) ^
                (g_stats.comp_cache_hits.load(std::memory_order_relaxed) * 31ULL) ^
                (g_stats.comp_cache_misses.load(std::memory_order_relaxed) * 131ULL) ^
                (g_stats.slab_pool_hits.load(std::memory_order_relaxed) * 257ULL) ^
                (g_stats.screen_blit_batches.load(std::memory_order_relaxed) * 521ULL) ^
                (g_stats.toggle_count.load(std::memory_order_relaxed) * 1031ULL) ^
                (g_stats.live_enabled.load(std::memory_order_relaxed) ? 1ULL : 0ULL);
            if (sig != last_stats_sig) {
                last_stats_sig = sig;
                write_stats_snapshot(paths::stats_path(), g_stats, g_active_gen_cb.version_str ? g_active_gen_cb.version_str : kTurboVersionStr);
            }
        }
    }
    return 0;
}

// ============================================================================
// ENGINE 1 DETOUR: PWBlockRender::Render
// ============================================================================
static void dispatch_template_kernel(PWBlockRender* br) {
    avx2_template_blend_rgb(br, br->blend_mode);
}

static inline bool is_valid_pow2_downsample(int32_t step, int32_t shift) {
    if (step < 2 || step > 64 || (step & (step - 1)) != 0) return false;
    if (shift < 2 || shift > 12) return false;
    return (1 << shift) == (step * step);
}

static void __fastcall detour_pw_block_render(PWBlockRender* br) {
    ScopedRbSubTimer rb_sub(&tl_rf.blk_top_ticks, &tl_rf.blk_top_calls);
    if (!br || !g_live_enabled.load(std::memory_order_relaxed)) {
        if (br && g_cfg.enable_stats) {
            g_stats.bypass_stock_calls.fetch_add(1, std::memory_order_relaxed);
        }
        g_orig_block_render(br);
        return;
    }

    // v3.7.33: Zero-contention TLS-batched stats + 1-in-64 QPC sampling for ALL hot compositor
    // modes (Normal=0, Multiply=2, Copy=30 -> eliminates 98.4% of cross-core lock xadd & QPC calls!).
    struct TlBlockStats {
        uint32_t seq             = 0;
        uint32_t norm_calls      = 0;
        uint64_t norm_pixels     = 0;
        uint64_t norm_qpc_ticks  = 0;
        uint32_t mult_calls      = 0;
        uint64_t mult_pixels     = 0;
        uint64_t mult_qpc_ticks  = 0;
        uint32_t copy_calls      = 0;
        uint64_t copy_pixels     = 0;
        uint64_t copy_qpc_ticks  = 0;
    };
    thread_local TlBlockStats tl_bs{};

    LARGE_INTEGER t0{}, t1{};
    const bool track = g_cfg.enable_stats;
    const bool sample_qpc = track && ((tl_bs.seq & 63u) == 0u);
    if (sample_qpc) QueryPerformanceCounter(&t0);

    bool handled = false;
    bool did_mt  = false;
    const uint32_t dst_fmt = br->dst_format_flags;
    const int32_t  dst_mod = br->dst_mode;
    const int32_t  bmode   = br->blend_mode;

    KernelFn chosen = nullptr;
    int category = 0;

    if (br->width > 0 && br->height > 0 && br->opacity >= 0 && br->opacity <= 256) {
        if (dst_fmt == 1u && dst_mod <= 1 && bmode == 0) {
            if (g_cfg.accel_alpha_only && br->src_alpha && br->dst_alpha &&
                br->mask == nullptr && br->alpha_threshold_en == 0 && br->tone_mode == 0) {
                chosen = &avx2_normal_alpha_only;
                category = 8;
            }
        } else if (br->src_format_flags == 1u && dst_fmt != 1u && (dst_fmt & 0x10u) == 0u &&
                   dst_mod <= 1 && (bmode == 0 || bmode == 29) && br->dst_bpp == 4 &&
                   br->src_alpha && br->dst_rgb && br->dst_alpha &&
                   br->mask == nullptr && br->tone_mode != 2 &&
                   g_cfg.accel_alpha_only_to_rgb) {
            // Engine 1v3 / 1v3b: Alpha-only / constant-color layer -> 32-bit BGRX (Normal=0 & Behind=29)
            // Verified at 0x1434911D0 (Normal) & 0x143485F10 (Behind): accelerates Smart Fill CommitFill by ~30x!
            chosen = (bmode == 29) ? &avx2_alpha_only_to_rgb_behind : &avx2_alpha_only_to_rgb;
            category = 9;
        } else if (dst_fmt != 1u && (dst_fmt & 0x10u) == 0u && br->src_rgb && br->src_alpha && br->dst_rgb && br->dst_alpha) {
            const bool is_rgb  = (br->src_format_flags & 0x20u) != 0u;
            const bool is_gray = !is_rgb && ((br->src_format_flags & 0x10u) != 0u);

            if (dst_mod > 1) {
                if (g_cfg.accel_zoomout && is_rgb && br->src_bpp == 4 && br->dst_bpp == 4 &&
                    br->use_layer_color == 0 && br->tone_mode == 0 &&
                    br->alpha_threshold_en == 0 && br->mask_threshold_en == 0 &&
                    is_valid_pow2_downsample(dst_mod, br->downsample_shift)) {
                    if (bmode == 0) {
                        chosen = &avx2_normal_zoomout_rgb;
                        category = 7;
                    } else if (bmode == 30) {
                        chosen = &avx2_copy_mode30_zoomout_rgb;
                        category = 7;
                    }
                }
            } else {
                const bool plain_rgb = is_rgb && br->use_layer_color == 0 && br->tone_mode == 0 &&
                                       br->src_bpp == 4 && br->dst_bpp == 4;

                if (bmode == 0) {
                    if (plain_rgb && g_cfg.accel_normal) {
                        if (br->mask == nullptr) {
                            if (br->opacity >= 256 && br->alpha_threshold_en == 0) {
                                chosen = (br->composite_alpha != 0) ? &avx2_normal_rgb_100_alpha1 : &avx2_normal_rgb_100_alpha0;
                                category = 1;
                            } else if (br->alpha_threshold_en == 0) {
                                chosen = &avx2_normal_rgb_opacity;
                                category = 1;
                            }
                        } else if (br->mask_threshold_en == 0 && br->alpha_threshold_en == 0) {
                            chosen = &avx2_normal_rgb_masked;
                            category = 1;
                        }
                    } else if (is_rgb && br->src_bpp == 4 && br->dst_bpp == 4 &&
                               (br->use_layer_color != 0 || br->tone_mode != 0) && g_cfg.accel_layer_color) {
                        chosen = &avx2_normal_rgb_layer_color;
                        category = 4;
                    } else if (is_gray && br->src_bpp == 1 && br->dst_bpp == 4) {
                        if (br->use_layer_color == 0 && br->tone_mode == 0 &&
                            br->alpha_threshold_en == 0 && br->mask_threshold_en == 0 && g_cfg.accel_grayscale) {
                            chosen = &avx2_normal_gray_plain;
                            category = 5;
                        } else if ((br->use_layer_color != 0 || br->tone_mode != 0) && g_cfg.accel_layer_color) {
                            chosen = &avx2_normal_gray_layer_color;
                            category = 4;
                        }
                    }
                } else if (bmode == 30 && g_cfg.accel_copy_mode30) {
                    if (br->mask == nullptr && br->opacity >= 256 && br->dst_bpp > 0) {
                        chosen = &avx2_copy_mode30_full;
                        category = 6;
                    } else if (br->src_bpp == 4 && br->dst_bpp == 4) {
                        chosen = &avx2_copy_mode30_blend;
                        category = 6;
                    }
                } else if (bmode == 2 && g_cfg.accel_multiply && plain_rgb && br->mask == nullptr) {
                    chosen = &avx2_multiply_rgb_fast;
                    category = 2;
                } else if (g_cfg.accel_template_modes && plain_rgb && is_accelerated_template_mode(bmode) &&
                           br->alpha_threshold_en == 0 && br->mask_threshold_en == 0) {
                    chosen = &dispatch_template_kernel;
                    category = 3;
                }
            }
        }
    }

    if (chosen) {
        if (g_in_parallel_for) {
            // Already running inside a parallel tile worker -> execute inline with ZERO nested MT overhead!
            chosen(br);
            did_mt = false;
        } else {
            if (g_cfg.worker_threads >= 2 &&
                static_cast<int64_t>(br->width) * static_cast<int64_t>(br->height) >= g_cfg.mt_min_pixels) {
                g_pool.ensure_init(g_cfg.worker_threads);
            }
            did_mt = g_pool.dispatch_strips(br, chosen, g_cfg.mt_min_pixels);
        }
        handled = true;
        if (track) {
            if (!did_mt && (category == 1 || category == 2 || category == 6)) {
                ++tl_bs.seq;
                const uint64_t px = static_cast<uint64_t>(br->width) * static_cast<uint64_t>(br->height);
                uint64_t qpc_est = 0;
                if (sample_qpc) {
                    QueryPerformanceCounter(&t1);
                    qpc_est = static_cast<uint64_t>(t1.QuadPart - t0.QuadPart) * 64ULL;
                }
                if (category == 1 && bmode == 0) {
                    ++tl_bs.norm_calls;
                    tl_bs.norm_pixels    += px;
                    tl_bs.norm_qpc_ticks += qpc_est;
                    if (tl_bs.norm_calls >= 64u) {
                        const uint64_t c = tl_bs.norm_calls;
                        g_stats.accel_normal_calls.fetch_add(c, std::memory_order_relaxed);
                        g_stats.total_calls.fetch_add(c, std::memory_order_relaxed);
                        g_stats.mode_calls[0].fetch_add(c, std::memory_order_relaxed);
                        g_stats.mode_pixels[0].fetch_add(tl_bs.norm_pixels, std::memory_order_relaxed);
                        if (tl_bs.norm_qpc_ticks) {
                            g_stats.mode_qpc_ticks[0].fetch_add(tl_bs.norm_qpc_ticks, std::memory_order_relaxed);
                        }
                        tl_bs.norm_calls = 0; tl_bs.norm_pixels = 0; tl_bs.norm_qpc_ticks = 0;
                    }
                    return;
                }
                if (category == 2 && bmode == 2) {
                    ++tl_bs.mult_calls;
                    tl_bs.mult_pixels    += px;
                    tl_bs.mult_qpc_ticks += qpc_est;
                    if (tl_bs.mult_calls >= 64u) {
                        const uint64_t c = tl_bs.mult_calls;
                        g_stats.accel_multiply_calls.fetch_add(c, std::memory_order_relaxed);
                        g_stats.total_calls.fetch_add(c, std::memory_order_relaxed);
                        g_stats.mode_calls[2].fetch_add(c, std::memory_order_relaxed);
                        g_stats.mode_pixels[2].fetch_add(tl_bs.mult_pixels, std::memory_order_relaxed);
                        if (tl_bs.mult_qpc_ticks) {
                            g_stats.mode_qpc_ticks[2].fetch_add(tl_bs.mult_qpc_ticks, std::memory_order_relaxed);
                        }
                        tl_bs.mult_calls = 0; tl_bs.mult_pixels = 0; tl_bs.mult_qpc_ticks = 0;
                    }
                    return;
                }
                if (category == 6 && bmode == 30) {
                    ++tl_bs.copy_calls;
                    tl_bs.copy_pixels    += px;
                    tl_bs.copy_qpc_ticks += qpc_est;
                    if (tl_bs.copy_calls >= 64u) {
                        const uint64_t c = tl_bs.copy_calls;
                        g_stats.accel_copy_calls.fetch_add(c, std::memory_order_relaxed);
                        g_stats.total_calls.fetch_add(c, std::memory_order_relaxed);
                        g_stats.mode_calls[30].fetch_add(c, std::memory_order_relaxed);
                        g_stats.mode_pixels[30].fetch_add(tl_bs.copy_pixels, std::memory_order_relaxed);
                        if (tl_bs.copy_qpc_ticks) {
                            g_stats.mode_qpc_ticks[30].fetch_add(tl_bs.copy_qpc_ticks, std::memory_order_relaxed);
                        }
                        tl_bs.copy_calls = 0; tl_bs.copy_pixels = 0; tl_bs.copy_qpc_ticks = 0;
                    }
                    return;
                }
            }
            switch (category) {
                case 1: g_stats.accel_normal_calls.fetch_add(1, std::memory_order_relaxed); break;
                case 2: g_stats.accel_multiply_calls.fetch_add(1, std::memory_order_relaxed); break;
                case 3: g_stats.accel_template_calls.fetch_add(1, std::memory_order_relaxed); break;
                case 4: g_stats.accel_layer_color_calls.fetch_add(1, std::memory_order_relaxed); break;
                case 5: g_stats.accel_grayscale_calls.fetch_add(1, std::memory_order_relaxed); break;
                case 6: g_stats.accel_copy_calls.fetch_add(1, std::memory_order_relaxed); break;
                case 7: g_stats.accel_zoomout_calls.fetch_add(1, std::memory_order_relaxed); break;
                case 8: g_stats.accel_alpha_only_calls.fetch_add(1, std::memory_order_relaxed); break;
                case 9: g_stats.accel_alpha_only_rgb_calls.fetch_add(1, std::memory_order_relaxed); break;
                default: break;
            }
            if (did_mt) g_stats.mt_dispatches.fetch_add(1, std::memory_order_relaxed);
        }
    } else if (track) {
        if (dst_fmt == 1u || (dst_fmt & 0x10u) != 0u || dst_mod > 1)
            g_stats.fb_dst_fmt_or_mode.fetch_add(1, std::memory_order_relaxed);
        else if ((br->src_format_flags & 0x20u) == 0u) {
            g_stats.fb_not_rgb.fetch_add(1, std::memory_order_relaxed);
            uint32_t nf = 0;
            if (br->mask != nullptr)      nf |= (1u << 0);
            if (br->use_layer_color != 0) nf |= (1u << 1);
            if (br->tone_mode != 0)       nf |= (1u << 2);
            if (br->src_alpha == nullptr) nf |= (1u << 3);
            if (br->dst_alpha == nullptr) nf |= (1u << 4);
            if (bmode != 0)               nf |= (1u << 5);
            if (dst_mod > 1)              nf |= (1u << 6);
            if (nf != 0) g_stats.not_rgb_flag_mask.fetch_or(nf, std::memory_order_relaxed);
            if (g_stats.sample_not_rgb_sig.load(std::memory_order_relaxed) == 0) {
                const uint64_t sig =
                    (static_cast<uint64_t>(br->src_format_flags & 0xFFFFu)) |
                    (static_cast<uint64_t>(dst_fmt & 0xFFFFu) << 16) |
                    (static_cast<uint64_t>(br->src_bpp & 0xFF) << 32) |
                    (static_cast<uint64_t>(br->dst_bpp & 0xFF) << 40) |
                    (static_cast<uint64_t>(bmode & 0xFF) << 48) |
                    (static_cast<uint64_t>(dst_mod & 0xFF) << 56);
                uint64_t zero = 0;
                g_stats.sample_not_rgb_sig.compare_exchange_strong(zero, sig, std::memory_order_relaxed);
            }
        }
        else if (br->use_layer_color != 0 || br->tone_mode != 0)
            g_stats.fb_color_or_tone.fetch_add(1, std::memory_order_relaxed);
        else if (br->src_bpp != 4 || br->dst_bpp != 4)
            g_stats.fb_bpp_mismatch.fetch_add(1, std::memory_order_relaxed);
        else if (bmode == 2 && (br->aligned8 == 0 || (br->width & 7) != 0))
            g_stats.fb_unaligned8.fetch_add(1, std::memory_order_relaxed);
        else
            g_stats.fb_mode_or_flags.fetch_add(1, std::memory_order_relaxed);
    }

    if (!handled) {
        if (track) g_stats.fallback_calls.fetch_add(1, std::memory_order_relaxed);
        g_orig_block_render(br);
    }

    if (track) {
        ++tl_bs.seq;
        g_stats.total_calls.fetch_add(1, std::memory_order_relaxed);
        const int idx = (bmode >= 0 && bmode < 40) ? bmode : 39;
        g_stats.mode_calls[idx].fetch_add(1, std::memory_order_relaxed);
        if (br->width > 0 && br->height > 0) {
            g_stats.mode_pixels[idx].fetch_add(
                static_cast<uint64_t>(br->width) * static_cast<uint64_t>(br->height),
                std::memory_order_relaxed
            );
        }
        if (sample_qpc) {
            QueryPerformanceCounter(&t1);
            g_stats.mode_qpc_ticks[idx].fetch_add(
                static_cast<uint64_t>(t1.QuadPart - t0.QuadPart) * 64ULL,
                std::memory_order_relaxed
            );
        }
    }
}

// ============================================================================
// ENGINE 2 DETOURS: PWZLibSwapCompressor (safe read-only LZ4T decode default)
// ============================================================================
static void* __fastcall detour_swap_compress(
    void* self, void* dst, uint32_t* dst_len_inout, const void* src, uint32_t src_len
) {
    if (g_live_enabled.load(std::memory_order_relaxed) &&
        self && dst && dst_len_inout && src && src_len >= 64u) {
        void* zlib_ctx = *reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(self) + 8);
        if (zlib_ctx != nullptr && g_cfg_ext.exp_swap_fast_zlib) {
            const uint32_t cap = *dst_len_inout;
            // v3.7.2+ Fast RFC-1950 Swap/Undo Zlib (100% standard RFC-1950 zlib readable by stock CSP!)
            const uint32_t written = swap_fast_zlib_compress_framed(
                reinterpret_cast<const uint8_t*>(src), src_len,
                reinterpret_cast<uint8_t*>(dst), cap
            );
            if (written > 0 && written <= cap) {
                *dst_len_inout = written;
                g_swap_fast_zlib_calls.fetch_add(1, std::memory_order_relaxed);
                g_swap_fast_zlib_raw_bytes.fetch_add(src_len, std::memory_order_relaxed);
                g_swap_fast_zlib_comp_bytes.fetch_add(written, std::memory_order_relaxed);
                return dst;
            }
        }
    }
    return g_orig_swap_compress(self, dst, dst_len_inout, src, src_len);
}

static void __fastcall detour_swap_decompress(void* self, void* dst, uint32_t dst_len, const void* src) {
    if (self && dst && src && swap_lz4_is_framed(reinterpret_cast<const uint8_t*>(src))) {
        if (swap_lz4_decompress_framed(reinterpret_cast<const uint8_t*>(src), reinterpret_cast<uint8_t*>(dst), dst_len)) {
            if (g_cfg.enable_stats) g_stats.swap_lz4_decompress_calls.fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }
    if (g_cfg.enable_stats) g_stats.swap_zlib_decompress_passthrough.fetch_add(1, std::memory_order_relaxed);
    g_orig_swap_decompress(self, dst, dst_len, src);
}

// ============================================================================
// ENGINE 3 DETOURS: PWTimeLinePlayer 1ms precision timer
// ============================================================================
static void __fastcall detour_timeline_ctrl_start(void* ctrl, int32_t a2, int32_t a3, int32_t a4) {
    if (tl_play_start.active && tl_play_start.t_ctrl_enter == 0ULL) {
        LARGE_INTEGER q{}; QueryPerformanceCounter(&q);
        tl_play_start.t_ctrl_enter = static_cast<uint64_t>(q.QuadPart);
    }
    timeline_3d_state().touch_frame_activity();
    if (ctrl) {
        g_playback_scrub.on_controller_start(ctrl, a2, a3, a4);
        if (void* tl = g_playback_scrub.get_active_timeline()) {
            timeline_3d_state().set_active_timeline(tl);
        }
    }
    g_orig_timeline_ctrl_start(ctrl, a2, a3, a4);
    if (tl_play_start.active) {
        LARGE_INTEGER q{}; QueryPerformanceCounter(&q);
        tl_play_start.t_ctrl_exit = static_cast<uint64_t>(q.QuadPart);
    }
    if (ctrl) {
        g_playback_scrub.on_controller_start(ctrl, a2, a3, a4);
        if (void* tl = g_playback_scrub.get_active_timeline()) {
            timeline_3d_state().set_active_timeline(tl);
        }
    }
}

static int32_t __fastcall detour_play_mgr_start(void* mgr, void* a2, void* a3, void* a4, void* a5) {
    g_playback_scrub.on_play_mgr_start(mgr);
    return g_orig_play_mgr_start(mgr, a2, a3, a4, a5);
}

static int32_t __fastcall detour_play_mgr_stop(void* mgr) {
    g_gpu_playback.on_play_stop(
        g_d3d11_presenter,
        reinterpret_cast<HWND>(g_canvas_last_blit_hwnd.load(std::memory_order_relaxed))
    );
    g_playback_scrub.on_play_mgr_stop(mgr);
    // Safety net: if StopMgr was invoked while [mgr + 0x78] == nullptr yet PWTimeLinePlayer is still
    // playing, stop the player cleanly so clicking Stop NEVER silently no-ops!
    g_playback_scrub.recover_desynced_player_on_stop_mgr(mgr);
    return g_orig_play_mgr_stop(mgr);
}

static void dump_precache_frames_summary_seh(void* renderer, const char* prefix, bool save_bmps, char* out_buf, size_t out_cap) noexcept {
    if (!out_buf || out_cap == 0) return;
    out_buf[0] = '\0';
    if (!renderer) {
        std::snprintf(out_buf, out_cap, "precache_dump: no_renderer");
        return;
    }
    int32_t cur_mip = -1;
    int32_t cached_mip = -1;
    int32_t entry_count = 0;
    struct FrameEntry { int32_t frame; void* off; };
    FrameEntry picks[6] = { {0, nullptr}, {1, nullptr}, {24, nullptr}, {48, nullptr}, {72, nullptr}, {95, nullptr} };
    void* first_off = nullptr;
    int32_t first_frame = -1;
    __try {
        const auto* r = reinterpret_cast<const uint8_t*>(renderer);
        cur_mip    = *reinterpret_cast<const int32_t*>(r + 0x90);
        cached_mip = *reinterpret_cast<const int32_t*>(r + 0x13F4);
        const auto* head = *reinterpret_cast<const uint8_t* const*>(r + 0x13E0);
        if (head) {
            const uint8_t* root = *reinterpret_cast<const uint8_t* const*>(head + 0x08);
            const uint8_t* stack[64]{};
            int sp = 0;
            const uint8_t* cur = root;
            int guard = 0;
            while ((sp > 0 || (cur && *(cur + 0x19) == 0u)) && guard < 2048) {
                ++guard;
                while (cur && *(cur + 0x19) == 0u && sp < 64) {
                    stack[sp++] = cur;
                    cur = *reinterpret_cast<const uint8_t* const*>(cur + 0x00);
                }
                if (sp <= 0) break;
                cur = stack[--sp];
                const int32_t fi = *reinterpret_cast<const int32_t*>(cur + 0x20);
                void* off = *reinterpret_cast<void* const*>(cur + 0x28);
                ++entry_count;
                if (!first_off && off) { first_off = off; first_frame = fi; }
                for (auto& pk : picks) {
                    if (pk.frame == fi && off) pk.off = off;
                }
                cur = *reinterpret_cast<const uint8_t* const*>(cur + 0x10);
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        std::snprintf(out_buf, out_cap, "precache_dump: seh_err");
        return;
    }

    int32_t fw = 0, fh = 0;
    if (first_off) {
        __try {
            fw = *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(first_off) + 0x60);
            fh = *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(first_off) + 0x64);
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }

    size_t pos = static_cast<size_t>(std::snprintf(
        out_buf, out_cap, "precache_tree: cur_mip=%d cached_mip=%d entries=%d f%d_dims=%dx%d",
        cur_mip, cached_mip, entry_count, first_frame, fw, fh));
    if (save_bmps) {
        for (const auto& pk : picks) {
            if (!pk.off) continue;
            char bmp[512]{};
            std::snprintf(bmp, sizeof(bmp), "%s\\%s_f%d.bmp", paths::autobench_out_dir_u8(), prefix ? prefix : "cold", pk.frame);
            int32_t w = 0, h = 0;
            uint64_t fnv = 0ULL;
            if (g_comp_cache.read_offscreen_hash_and_bmp_seh(pk.off, w, h, fnv, bmp)) {
                if (pos + 40 < out_cap) {
                    pos += static_cast<size_t>(std::snprintf(
                        out_buf + pos, out_cap - pos, " f%d=%016llX",
                        pk.frame, static_cast<unsigned long long>(fnv)));
                }
            }
        }
    }
}

// Verified @ 0x142EE4DB2..0x142EE4E29 and 0x142AE5DB0..0x142AE5DC8 (CSP 5.2.1.0):
// Resolves PWCanvasViewRenderer* directly from PlayMgr* (lock weak_ptr at [mgr+0x68/+0x70] ->
// PlayMgr::OwnerToCanvasView 0x2ADBD90 -> CanvasView::GetRenderer 0x2ADCEE0; both consume their
// input BoostSharedPtr refcount and return a +1 strong ref in out).
static bool resolve_renderer_from_play_mgr_seh(void* mgr, BoostSharedPtr& out_ren_sp) noexcept {
    out_ren_sp = BoostSharedPtr{ nullptr, nullptr };
    if (!mgr) return false;
    using SpTransformFn = BoostSharedPtr*(__fastcall*)(BoostSharedPtr* out_sp, BoostSharedPtr* in_consumed);
    using SpDtorFn      = void(__fastcall*)(BoostSharedPtr* sp);
    const auto fn_to_view = g_sym_table.helper_fn<SpTransformFn>("PlayMgr::OwnerToCanvasView");
    const auto fn_to_ren  = g_sym_table.helper_fn<SpTransformFn>("CanvasView::GetRenderer");
    const auto fn_dtor    = g_sym_table.helper_fn<SpDtorFn>("SharedPtr::Dtor");
    if (!fn_to_view || !fn_to_ren || !fn_dtor) return false;
    __try {
        const auto* m = reinterpret_cast<const uint8_t*>(mgr);
        uint8_t* ctrl = *reinterpret_cast<uint8_t* const*>(m + 0x70);
        if (!ctrl || reinterpret_cast<uintptr_t>(ctrl) < 0x10000ULL) return false;
        auto* uses = reinterpret_cast<volatile long*>(ctrl + 0x08);
        long c = *uses;
        bool locked = false;
        while (c > 0 && c < (1L << 24)) {
            const long prev = _InterlockedCompareExchange(uses, c + 1, c);
            if (prev == c) { locked = true; break; }
            c = prev;
        }
        if (!locked) return false;
        uint8_t* owner_px = *reinterpret_cast<uint8_t* const*>(m + 0x68);
        BoostSharedPtr sp_owner{ owner_px, ctrl };
        if (!owner_px || reinterpret_cast<uintptr_t>(owner_px) < 0x10000ULL) {
            fn_dtor(&sp_owner);
            return false;
        }
        BoostSharedPtr sp_view{ nullptr, nullptr };
        fn_to_view(&sp_view, &sp_owner); // consumes sp_owner
        if (!sp_view.ptr) {
            if (sp_view.ctrl) fn_dtor(&sp_view);
            return false;
        }
        fn_to_ren(&out_ren_sp, &sp_view); // consumes sp_view
        return out_ren_sp.ptr != nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out_ren_sp = BoostSharedPtr{ nullptr, nullptr };
        return false;
    }
}

static int32_t __fastcall detour_play_start_cmd(void* mgr, void* play_settings, int32_t clear_precache) {
    g_playback_scrub.on_play_mgr_start(mgr);
    const bool forced_cold = g_cold_bench_force_cold.exchange(false, std::memory_order_acq_rel);
    if (forced_cold) {
        clear_precache = 1;
        g_comp_cache.clear();
        g_stats.direct_reject_mask.store(0, std::memory_order_relaxed);
    }
    const PlayStartTraceCtx prev = tl_play_start;
    tl_play_start = PlayStartTraceCtx{};
    tl_play_start.active     = true;
    tl_play_start.clear_flag = clear_precache;
    LARGE_INTEGER q0{}; QueryPerformanceCounter(&q0);
    tl_play_start.t_enter = static_cast<uint64_t>(q0.QuadPart);

    int32_t ret = 0;
    {
        if (g_cold_bench_reset_gp_vram.exchange(false, std::memory_order_acq_rel)) {
            g_gpu_playback.release_all(g_d3d11_presenter, false);
        }
        BoostSharedPtr mgr_ren_sp{ nullptr, nullptr };
        void* fallback_ren = g_last_precache_renderer.load(std::memory_order_acquire);
        if (g_live_enabled.load(std::memory_order_relaxed) &&
            resolve_renderer_from_play_mgr_seh(mgr, mgr_ren_sp) && mgr_ren_sp.ptr) {
            fallback_ren = mgr_ren_sp.ptr;
        }
        auto gp_play_guard = g_live_enabled.load(std::memory_order_relaxed)
            ? g_gpu_playback.on_play_start(play_settings, g_d3d11_presenter, fallback_ren)
            : GpuPlaybackController::PlayStartGuard{};
        if (mgr_ren_sp.ptr || mgr_ren_sp.ctrl) {
            using SpDtorFn = void(__fastcall*)(BoostSharedPtr*);
            if (auto fn_dtor = g_sym_table.helper_fn<SpDtorFn>("SharedPtr::Dtor")) {
                fn_dtor(&mgr_ren_sp);
            }
        }
        ScopedPreRenderPoolWarm pool_warm(g_live_enabled.load(std::memory_order_relaxed));
        ret = g_orig_play_start_cmd(mgr, play_settings, clear_precache);
    }

    g_cold_bench_prof_cancel.store(true, std::memory_order_release);
    if (forced_cold) {
        const bool want_dump = g_cold_bench_dump_frames.exchange(false, std::memory_order_acq_rel);
        dump_precache_frames_summary_seh(
            g_last_precache_renderer.load(std::memory_order_acquire),
            g_cold_bench_dump_prefix, want_dump,
            g_cold_bench_dump_summary, sizeof(g_cold_bench_dump_summary)
        );
    }

    LARGE_INTEGER q1{}; QueryPerformanceCounter(&q1);
    const uint64_t t_end = static_cast<uint64_t>(q1.QuadPart);
    const uint64_t tot_us = (t_end > tl_play_start.t_enter) ? rb_qpc_to_us(t_end - tl_play_start.t_enter) : 0ULL;
    const uint64_t pre_us = (tl_play_start.t_first_pre > tl_play_start.t_enter)
        ? rb_qpc_to_us(tl_play_start.t_first_pre - tl_play_start.t_enter) : 0ULL;
    const uint64_t lp_us  = (tl_play_start.t_last_pre_end > tl_play_start.t_first_pre && tl_play_start.t_first_pre > 0ULL)
        ? rb_qpc_to_us(tl_play_start.t_last_pre_end - tl_play_start.t_first_pre) : 0ULL;
    const uint64_t post_ref = (tl_play_start.t_last_pre_end > 0ULL) ? tl_play_start.t_last_pre_end : tl_play_start.t_enter;
    const uint64_t post_us = (tl_play_start.t_ctrl_enter > post_ref)
        ? rb_qpc_to_us(tl_play_start.t_ctrl_enter - post_ref) : 0ULL;
    const uint64_t ctrl_us = (tl_play_start.t_ctrl_exit > tl_play_start.t_ctrl_enter && tl_play_start.t_ctrl_enter > 0ULL)
        ? rb_qpc_to_us(tl_play_start.t_ctrl_exit - tl_play_start.t_ctrl_enter) : 0ULL;

    g_play_start_stats.starts.fetch_add(1, std::memory_order_relaxed);
    g_play_start_stats.last_total_us.store(tot_us, std::memory_order_relaxed);
    g_play_start_stats.last_preloop_us.store(pre_us, std::memory_order_relaxed);
    g_play_start_stats.last_loop_us.store(lp_us, std::memory_order_relaxed);
    g_play_start_stats.last_postloop_us.store(post_us, std::memory_order_relaxed);
    g_play_start_stats.last_ctrl_start_us.store(ctrl_us, std::memory_order_relaxed);
    g_play_start_stats.last_frames.store(tl_play_start.frames, std::memory_order_relaxed);
    g_play_start_stats.last_zc_skips.store(tl_play_start.zc_skips, std::memory_order_relaxed);
    g_play_start_stats.last_load_hits.store(tl_play_start.load_hits, std::memory_order_relaxed);
    g_play_start_stats.last_load_misses.store(tl_play_start.load_misses, std::memory_order_relaxed);
    g_play_start_stats.last_clear_flag.store(clear_precache, std::memory_order_relaxed);
    if (ret != 0) {
        g_play_start_stats.pending_play_done_qpc.store(t_end, std::memory_order_release);
    }

    static std::atomic<int> s_ps_logs{0};
    if (s_ps_logs.fetch_add(1, std::memory_order_relaxed) < 24) {
        FILE* df = nullptr;
        if (_wfopen_s(&df, paths::diag_log_path(), L"a") == 0 && df) {
            std::fprintf(df,
                "[PLAY-START] ret=%d clr=%d total=%.2fms (pre=%.2f loop=%.2f post=%.2f ctrl=%.2f) frames=%llu zc_skip=%llu hit=%llu miss=%llu clears=%llu(rva=0x%llX/0x%llX)\n",
                ret, clear_precache,
                static_cast<double>(tot_us) / 1000.0,
                static_cast<double>(pre_us) / 1000.0,
                static_cast<double>(lp_us) / 1000.0,
                static_cast<double>(post_us) / 1000.0,
                static_cast<double>(ctrl_us) / 1000.0,
                static_cast<unsigned long long>(tl_play_start.frames),
                static_cast<unsigned long long>(tl_play_start.zc_skips),
                static_cast<unsigned long long>(tl_play_start.load_hits),
                static_cast<unsigned long long>(tl_play_start.load_misses),
                static_cast<unsigned long long>(g_play_start_stats.total_clear_calls.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_play_start_stats.last_clear_caller_rva.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_play_start_stats.last_clear_caller2_rva.load(std::memory_order_relaxed)));
            std::fclose(df);
        }
    }
    tl_play_start = prev;
    return ret;
}

static void __fastcall detour_timeline_player_tick(void* player) {
    if (player) {
        g_playback_scrub.on_player_start(player);
        const uint32_t off_tl = g_csp_structs.tl_player_timeline;
        void* tl = *reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(player) + off_tl);
        if (tl) timeline_3d_state().set_active_timeline(tl);
    }
    if (g_live_enabled.load(std::memory_order_relaxed) &&
        g_cfg.feature_playback_scrub &&
        g_playback_scrub.should_suppress_timer_tick(player)) {
        return;
    }
    const auto loop_guard = g_live_enabled.load(std::memory_order_relaxed)
        ? g_temp_loop.begin_player_override(player, g_cfg, g_cfg_ext)
        : TimelineTempLoopEngine::SavedPlayerLoopState{};
    g_orig_timeline_player_tick(player);
    g_temp_loop.end_player_override(loop_guard);
}

static void __fastcall detour_timeline_start(void* self, int32_t a2, int32_t a3, int32_t a4) {
    const uint32_t off_tl   = g_csp_structs.tl_player_timeline;
    const uint32_t off_play = (off_tl == 0x28u) ? 0x08u : 0x18u;
    if (self) {
        g_playback_scrub.on_player_start(self);
        void* tl = *reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(self) + off_tl);
        if (tl) timeline_3d_state().set_active_timeline(tl);
    }
    const auto loop_guard = g_live_enabled.load(std::memory_order_relaxed)
        ? g_temp_loop.begin_player_override(self, g_cfg, g_cfg_ext)
        : TimelineTempLoopEngine::SavedPlayerLoopState{};
    if (g_live_enabled.load(std::memory_order_relaxed) && g_cfg.accel_timeline_timer && self) {
        void* timer_key = (off_tl == 0x28u) ? (reinterpret_cast<uint8_t*>(self) + 0x10) : self;
        const bool was_playing = (*reinterpret_cast<int32_t*>(reinterpret_cast<uint8_t*>(self) + off_play) == 1);
        g_in_timeline_start = true;
        g_orig_timeline_start(self, a2, a3, a4);
        g_in_timeline_start = false;
        g_temp_loop.end_player_override(loop_guard);
        const bool now_playing = (*reinterpret_cast<int32_t*>(reinterpret_cast<uint8_t*>(self) + off_play) == 1);
        if (!was_playing && now_playing) {
            playback_register_timer(timer_key);
        } else if (was_playing && !now_playing) {
            playback_unregister_timer(timer_key);
        }
        return;
    }
    g_orig_timeline_start(self, a2, a3, a4);
    g_temp_loop.end_player_override(loop_guard);
}

static inline void ensure_tl_scroll_cache_helpers() noexcept {
    static bool s_bound = false;
    if (!s_bound) {
        auto c  = g_sym_table.helper_fn<TimelineOverscanScrollCache::CreateOffFn>("PWOffscreen::Create");
        auto i  = g_sym_table.helper_fn<TimelineOverscanScrollCache::InitRgbaFn>("PWOffscreen::InitRgba");
        auto gw = g_sym_table.helper_fn<TimelineOverscanScrollCache::GetDimFn>("PWOffscreen::GetW");
        auto gh = g_sym_table.helper_fn<TimelineOverscanScrollCache::GetDimFn>("PWOffscreen::GetH");
        auto d  = g_sym_table.helper_fn<TimelineOverscanScrollCache::SpDtorFn>("SharedPtr::Dtor");
        if (c && i && gw && gh && d) {
            g_tl_scroll_cache.init_helpers(c, i, gw, gh, d);
            s_bound = true;
        }
    }
}

// ============================================================================
// Engine 83 PR 2: GPU Timeline glue (deps callbacks, notify-only hooks, present entry points).
// Every Engine 83 present entry point (draw detours, window blit, overlay, timer) enters ScopedPureUiOverlayOp
// (verify_csp_turbo_dll.py lints the e83_* entry points and every g_timeline_gpu present call site).
// ============================================================================
static bool e83_dep_device(void*, TimelineGpu::DeviceRef& out) {
    if (!g_d3d11_presenter.ensure_device()) return false;
    const auto r = g_d3d11_presenter.device_ref();
    out.dev = r.dev; out.ctx = r.ctx; out.gen = r.device_gen;
    return r.dev != nullptr && r.ctx != nullptr;
}
static void e83_dep_device_lost(void*, HRESULT hr) { g_d3d11_presenter.handle_device_lost_hr(hr); }
static void e83_dep_report_vram(void*, uint64_t bytes) { g_d3d11_presenter.set_external_layer_vram_bytes(bytes); }
static bool e83_dep_gesture_now(void*) {
    return g_stats.playback_active_timers.load(std::memory_order_relaxed) > 0 ||
           timeline_3d_state().lmb_scrub_hold.load(std::memory_order_relaxed) ||
           g_playback_scrub.is_dragging() || g_temp_loop.is_dragging();
}
static uint32_t e83_dep_host_gates(void*) {
    uint32_t g = 0u;
    if (!g_live_enabled.load(std::memory_order_relaxed) || !g_cfg.enabled || !g_cfg_ext.exp_gpu_timeline ||
        g_wave_b_deactivated.load(std::memory_order_relaxed)) {
        g |= tlg::kGateDisabled;
    }
    if (g_d3d11_presenter.attach_owner() == D3D11FlipPresenter::AttachOwner::ViewportFlip) g |= tlg::kGateViewportFlip;
    if (g_d3d11_presenter.is_permanently_disabled() || g_composition_host.permanently_disabled() ||
        g_composition_host.in_backoff()) {
        g |= tlg::kGateDevice;
    }
    return g;
}
static HWND e83_dep_main_hwnd(void*) {
    return reinterpret_cast<HWND>(static_cast<uintptr_t>(g_stats.main_hwnd_seen.load(std::memory_order_relaxed)));
}
static bool e83_dep_temp_loop(void*, const RECT& ruler_dev, double fw, int32_t sx, DpiScale s, TempLoopPrims& out) {
    return g_temp_loop.gpu_overlay_prims(ruler_dev, fw, sx, s, out, g_cfg, g_cfg_ext);
}
static DWORD e83_dep_ui_tid(void*) { return static_cast<DWORD>(g_canvas_blit_tid.load(std::memory_order_relaxed)); }
static bool e83_dep_external_limiter(void*) { return detect_external_frame_limiter_module() != nullptr; }
static void CALLBACK e83_timer_proc(HWND, UINT, UINT_PTR, DWORD) {
    ScopedPureUiOverlayOp ui_op;
    g_timeline_gpu.tick(GetTickCount64());
}
static void e83_tick_from_msg(uint64_t now_ms) {
    ScopedPureUiOverlayOp ui_op;
    if (GetCurrentThreadId() != g_canvas_blit_tid.load(std::memory_order_relaxed)) return;
    e83_sync_settings();
    if (g_timeline_gpu.engaged() || g_timeline_gpu.holds_vram()) g_timeline_gpu.tick(now_ms);
}
// TimelineTempLoopEngine::invalidate_ruler() -> GPU over-pass at display rate while leased.
static bool e83_overlay_changed_cb() {
    ScopedPureUiOverlayOp ui_op;
    return g_timeline_gpu.overlay_changed();
}
static TimelineGpu::Settings e83_settings_from_cfg() {
    TimelineGpu::Settings st{};
    st.enabled         = g_cfg_ext.exp_gpu_timeline;
    st.vram_mb         = g_cfg_ext.gpu_timeline_vram_mb;
    st.settle_ms       = g_cfg_ext.gpu_timeline_settle_ms;
    st.kind_mask       = g_cfg_ext.gpu_timeline_kind_mask;
    st.parity_every    = g_cfg_ext.gpu_timeline_parity_every;
    st.watchdog_ms     = g_cfg_ext.gpu_timeline_watchdog_ms;
    st.idle_release_ms = g_cfg_ext.gpu_timeline_idle_release_ms;
    return st;
}
static void e83_sync_settings() {
    TimelineGpu::Settings st = e83_settings_from_cfg();
    st.enabled = st.enabled && g_live_enabled.load(std::memory_order_relaxed) && g_cfg.enabled;
    if (!(TimelineGpu::clamp_settings(st) == g_timeline_gpu.settings())) g_timeline_gpu.on_settings_changed(st);
}
static void init_timeline_gpu(uint8_t* base) {
    TimelineGpu::Deps d{};
    d.exe_base    = base;
    d.host        = &g_composition_host;
    d.device      = &e83_dep_device;
    d.device_lost = &e83_dep_device_lost;
    d.report_vram = &e83_dep_report_vram;
    d.gesture_now = &e83_dep_gesture_now;
    d.host_gates  = &e83_dep_host_gates;
    d.main_hwnd   = &e83_dep_main_hwnd;
    d.temp_loop   = &e83_dep_temp_loop;
    d.ui_tid      = &e83_dep_ui_tid;
    d.external_limiter = &e83_dep_external_limiter;
    d.timer_proc  = &e83_timer_proc;
    g_timeline_gpu.init(d);
    e83_sync_settings();
    g_temp_loop.set_overlay_changed_cb(&e83_overlay_changed_cb);
}

// PWTrackListView::ScrollImpl (0x323FC30) - notify-only (P1-5). The original runs FIRST and unconditionally; the
// hook only flags "view moved" (PR 3: a continuing pan / zoom / v-scroll leases the GPU Timeline). The stolen prologue starts with
// `mov r11,rsp; mov [r11+20h],r9d`: it relocates safely because the trampoline is CALLED from this detour, so r11
// is recomputed from the trampoline's own frame and the r9d spill lands in this call's home space.
static void __fastcall detour_tl_scroll_impl(void* track_list, int32_t new_sx, int32_t new_sy, int32_t flag) {
    g_orig_tl_scroll_impl(track_list, new_sx, new_sy, flag);
    g_timeline_gpu.notify(Change::View);
}
// PWTimeLineView::UpdateDirtyFlags (0x2E02BE0) - notify-only (P1-5). Mask passed through untouched; re-entrant
// notifies (synchronous inside the model observer, or mid-render) only set atomics consumed at the next paint/tick.
static void __fastcall detour_tl_update_dirty_flags(void* timeline_view, uint32_t mask) {
    g_orig_tl_update_dirty(timeline_view, mask);
    g_timeline_gpu.notify(Change::Model, mask);
}

static void __fastcall detour_tl_track_clip_draw(void* track_view, void* gc) {
    // v3.8.7: Mark Timeline UI offscreen drawing as pure UI so TileEntry::UnlockWrite
    // (including worker threads in copy_rect_simple_mt) NEVER falsely trips
    // is_active_brush_stroke(150ms), g_gpu_canvas_write_dirty, or RunningFileHistory!
    ScopedPureUiOverlayOp ui_op;
    // Engine 83 PR 2 (P1-4): decide BEFORE Engine 80. While leased / harvesting, Engine 80 is bypassed (its
    // overscan render spoofs rc / sx / sy, which the live sample and the harvest must never see).
    if (track_view && gc && g_live_enabled.load(std::memory_order_relaxed)) {
        const Paint e83 = g_timeline_gpu.on_stock_draw(View::Clip, track_view);
        if (e83 == Paint::Skip) return;
        if (g_timeline_gpu.engaged()) {
            // PR 3: CSP's own Draw (overscan-inflated under SEH __finally when a pan harvest is planned) + harvest.
            g_timeline_gpu.run_engaged_draw(View::Clip, track_view, gc, g_orig_tl_track_clip_draw);
            return;
        }
    }
    if (track_view && gc &&
        g_live_enabled.load(std::memory_order_relaxed) &&
        g_cfg_ext.exp_timeline_ui_turbo &&
        g_orig_pwoff_copy_rect &&
        GetCurrentThreadId() == g_canvas_blit_tid.load(std::memory_order_relaxed) &&
        (g_stats.playback_active_timers.load(std::memory_order_relaxed) == 0) &&
        !g_playback_scrub.is_dragging() &&
        !timeline_3d_state().lmb_scrub_hold.load(std::memory_order_relaxed)) {
        ensure_tl_scroll_cache_helpers();
        static constexpr TimelineOverscanScrollCache::ViewSpec kTrackSpec{
            0x248u, 0x268u, 0x270u, 0x274u, 0x278u, 0x3A8u, true, false
        };
        if (g_tl_scroll_cache.try_draw(
                g_orig_tl_track_clip_draw, track_view, gc, kTrackSpec,
                g_orig_pwoff_copy_rect, g_canvas_mt, g_fast_canvas_pool,
                g_cfg.parallel_for_threads, g_stats)) {
            return;
        }
    }
    g_orig_tl_track_clip_draw(track_view, gc);
}

static void __fastcall detour_tl_ruler_draw(void* ruler_view, void* gc) {
    ScopedPureUiOverlayOp ui_op;
    bool handled = false;
    // Engine 83 PR 2 (P1-4): before Engine 80; Skip still runs the Temp Loop / active-timeline side effects below.
    if (ruler_view && gc && g_live_enabled.load(std::memory_order_relaxed)) {
        const Paint e83 = g_timeline_gpu.on_stock_draw(View::Ruler, ruler_view);
        if (e83 == Paint::Skip) {
            handled = true;
        } else if (g_timeline_gpu.engaged()) {
            g_timeline_gpu.run_engaged_draw(View::Ruler, ruler_view, gc, g_orig_tl_ruler_draw);
            handled = true;
        }
    }
    if (!handled && ruler_view && gc &&
        g_live_enabled.load(std::memory_order_relaxed) &&
        g_cfg_ext.exp_timeline_ui_turbo &&
        g_orig_pwoff_copy_rect &&
        GetCurrentThreadId() == g_canvas_blit_tid.load(std::memory_order_relaxed) &&
        (g_stats.playback_active_timers.load(std::memory_order_relaxed) == 0) &&
        !g_playback_scrub.is_dragging() &&
        !timeline_3d_state().lmb_scrub_hold.load(std::memory_order_relaxed)) {
        ensure_tl_scroll_cache_helpers();
        static constexpr TimelineOverscanScrollCache::ViewSpec kRulerSpec{
            0x248u, 0x260u, 0x268u, 0u, 0u, 0x318u, false, true
        };
        handled = g_tl_scroll_cache.try_draw(
            g_orig_tl_ruler_draw, ruler_view, gc, kRulerSpec,
            g_orig_pwoff_copy_rect, g_canvas_mt, g_fast_canvas_pool,
            g_cfg.parallel_for_threads, g_stats);
    }
    if (!handled) {
        g_orig_tl_ruler_draw(ruler_view, gc);
    }
    if (ruler_view && g_live_enabled.load(std::memory_order_relaxed)) {
        g_temp_loop.on_ruler_draw(ruler_view, g_cfg, g_cfg_ext);
        if (void* tl = g_temp_loop.get_ruler_timeline()) {
            timeline_3d_state().set_active_timeline(tl);
        }
    }
}

static void __fastcall detour_tl_layout_draw(void* layout_view, void* gc) {
    ScopedPureUiOverlayOp ui_op;
    g_orig_tl_layout_draw(layout_view, gc);
    if (layout_view && g_live_enabled.load(std::memory_order_relaxed)) {
        g_temp_loop.on_layout_draw(layout_view, g_cfg, g_cfg_ext);
        if (void* tl = g_temp_loop.get_ruler_timeline()) {
            timeline_3d_state().set_active_timeline(tl);
        }
    }
}

static void* __fastcall detour_timeline_dtor(void* self, uint32_t flags) {
    if (self) {
        const uint32_t off_tl = g_csp_structs.tl_player_timeline;
        g_playback_scrub.on_player_dtor(self);
        void* tl = *reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(self) + off_tl);
        if (tl) {
            timeline_3d_state().clear_active_timeline(tl);
            g_temp_loop.on_timeline_destroyed(tl);
        }
        void* timer_key = (off_tl == 0x28u) ? (reinterpret_cast<uint8_t*>(self) + 0x10) : self;
        playback_unregister_timer(timer_key);
    }
    return g_orig_timeline_dtor(self, flags);
}

// v3.7.2: PWTimeLinePlayer::StopThread (0x30EFD00) — called by both Stop & Pause in CSP 5.2.1.0!
// Ensures timeBeginPeriod(1) refcount is cleanly released on every stop/pause with zero timer leak.
static void __fastcall detour_timeline_stop_thread(void* self) {
    if (self) {
        const uint32_t off_tl = g_csp_structs.tl_player_timeline;
        void* timer_key = (off_tl == 0x28u) ? (reinterpret_cast<uint8_t*>(self) + 0x10) : self;
        playback_unregister_timer(timer_key);
    }
    g_orig_timeline_stop_thread(self);
}

static void __fastcall detour_timeline_emit_frame(void* player, double frame, int32_t stop_first) {
    if (stop_first == 0) {
        const uint64_t pending_qpc = g_play_start_stats.pending_play_done_qpc.exchange(0ULL, std::memory_order_acq_rel);
        if (pending_qpc != 0ULL) {
            LARGE_INTEGER qe{}; QueryPerformanceCounter(&qe);
            const uint64_t cur_qpc = static_cast<uint64_t>(qe.QuadPart);
            if (cur_qpc > pending_qpc) {
                g_play_start_stats.last_to_first_emit_us.store(rb_qpc_to_us(cur_qpc - pending_qpc), std::memory_order_relaxed);
            }
        }
    }
    if (player) {
        const uint32_t off_tl = g_csp_structs.tl_player_timeline;
        if (stop_first == 0) {
            g_playback_scrub.on_player_start(player);
        }
        void* tl = *reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(player) + off_tl);
        if (tl) timeline_3d_state().set_active_timeline(tl);
        if (stop_first != 0) {
            void* timer_key = (off_tl == 0x28u) ? (reinterpret_cast<uint8_t*>(player) + 0x10) : player;
            playback_unregister_timer(timer_key);
        }
    }
    timeline_3d_state().set_playback_frame(frame);
    g_canvas_content_gen.fetch_add(1, std::memory_order_release);
    int64_t fbits = 0;
    std::memcpy(&fbits, &frame, sizeof(fbits));
    const int64_t prev_fbits = g_gpu_last_emit_frame_bits.exchange(fbits, std::memory_order_acq_rel);
    void* const prev_player  = g_gpu_last_emit_player.exchange(player, std::memory_order_acq_rel);
    const bool frame_changed = (stop_first != 0) || (player != prev_player) || (fbits != prev_fbits);
    if (frame_changed) {
        g_gpu_scene_gen.fetch_add(1, std::memory_order_release);
    }
    g_guide_layer_cache.bump_epoch();
    g_tl_scroll_cache.bump_epoch();
    if (g_cfg.enable_stats) g_stats.timeline_emit_frames.fetch_add(1, std::memory_order_relaxed);
    g_orig_timeline_emit_frame(player, frame, stop_first);
    // Phase 2C: Kick off background CPU tile-plan + tile-staging + resample prep immediately after
    // EmitFrame updates keyframe transforms, overlapping with CSP's Timeline UI / message pump!
    if (frame_changed &&
        stop_first == 0 &&
        g_live_enabled.load(std::memory_order_relaxed) &&
        g_gpu_playback.is_playing_or_armed() &&
        GetCurrentThreadId() == g_canvas_blit_tid.load(std::memory_order_relaxed)) {
        g_gpu_playback.kick_async_preplan(
            g_gpu_scene_gen.load(std::memory_order_acquire),
            g_gpu_tile_write_seq.load(std::memory_order_acquire),
            g_d3d11_presenter,
            g_resample_pool,
            g_cfg.parallel_for_threads >= 2 ? g_cfg.parallel_for_threads : 8u
        );
    }
}

static void __fastcall detour_timeline_set_frame(void* tl, double frame) {
    if (tl) {
        const double prev_frame = *reinterpret_cast<const double*>(reinterpret_cast<uint8_t*>(tl) + 0x20);
        *reinterpret_cast<double*>(reinterpret_cast<uint8_t*>(tl) + 0x20) = frame;
        g_canvas_content_gen.fetch_add(1, std::memory_order_release);
        const bool frame_changed = (prev_frame != frame);
        if (frame_changed) {
            g_gpu_scene_gen.fetch_add(1, std::memory_order_release);
        }
        g_guide_layer_cache.bump_epoch();
        g_tl_scroll_cache.bump_epoch();
        const bool playing_now = (g_stats.playback_active_timers.load(std::memory_order_relaxed) > 0);
        if (timeline_3d_state().on_frame_set(tl, frame, playing_now) && g_cfg.enable_stats) {
            g_stats.timeline_frame_sets.fetch_add(1, std::memory_order_relaxed);
        }
        if (!playing_now && frame_changed) {
            g_gpu_scrub_burst.arm_immediate(GetTickCount64());
            if (g_live_enabled.load(std::memory_order_relaxed) &&
                g_gpu_playback.is_playing_or_armed() &&
                GetCurrentThreadId() == g_canvas_blit_tid.load(std::memory_order_relaxed)) {
                g_gpu_playback.kick_async_preplan(
                    g_gpu_scene_gen.load(std::memory_order_acquire),
                    g_gpu_tile_write_seq.load(std::memory_order_acquire),
                    g_d3d11_presenter,
                    g_resample_pool,
                    g_cfg.parallel_for_threads >= 2 ? g_cfg.parallel_for_threads : 8u
                );
            }
        }
        if (!playing_now && g_expanded_actions.is_recording_fast()) {
            g_expanded_actions.on_timeline_frame_changed_event(frame);
        }
    }
}

static double __fastcall detour_timeline_get_frame(void* tl) {
    if (!tl) return 0.0;
    const double frame = *reinterpret_cast<const double*>(reinterpret_cast<const uint8_t*>(tl) + 0x20);
    timeline_3d_state().on_frame_read(tl, frame);
    return frame;
}

static void __fastcall detour_timer_start_impl(void* timer, int32_t event_id, PWDuration* interval, void* callback) {
    if (timer && interval && timer == g_wm_timer_guard.undo_timer_ptr() && interval->nanoseconds >= 0) {
        g_wm_timer_guard.arm_undo_deadline(rb_now_us(), interval->nanoseconds / 1000000LL);
    }
    if (interval && !g_in_timeline_start && g_stats.playback_active_timers.load(std::memory_order_relaxed) == 0) {
        const int64_t ms = interval->nanoseconds / 1000000LL;
        if (ms <= 10LL)      g_nonpb_pwtimer_le10.fetch_add(1, std::memory_order_relaxed);
        else if (ms <= 20LL) g_nonpb_pwtimer_11_20.fetch_add(1, std::memory_order_relaxed);
        else if (ms <= 40LL) g_nonpb_pwtimer_21_40.fetch_add(1, std::memory_order_relaxed);
        else                 g_nonpb_pwtimer_gt40.fetch_add(1, std::memory_order_relaxed);
    }
    if (g_in_timeline_start && g_live_enabled.load(std::memory_order_relaxed) && g_cfg.accel_timeline_timer && interval) {
        const int64_t target_ns = static_cast<int64_t>(g_cfg.playback_timer_ms) * 1000000LL;
        if (interval->nanoseconds > target_ns && interval->nanoseconds <= 50000000LL) {
            PWDuration tighter = *interval;
            tighter.nanoseconds = target_ns;
            g_orig_timer_start(timer, event_id, &tighter, callback);
            return;
        }
    }
    g_orig_timer_start(timer, event_id, interval, callback);
}

static void __fastcall detour_timer_stop(void* timer, int32_t event_id) {
    if (timer) {
        if (timer == g_wm_timer_guard.undo_timer_ptr()) {
            g_wm_timer_guard.disarm_undo_deadline();
        }
        playback_unregister_timer(timer);
    }
    g_orig_timer_stop(timer, event_id);
}

// ============================================================================
// ENGINE 4 + 5 DETOURS: UXD2DBitmapCache & SQLiteTurbo
// ============================================================================
static void __fastcall detour_ux_surface_draw(UXDrawClosure* closure, ID2D1DeviceContext* dc) {
    ScopedRbSubTimer rb_sub(&tl_rf.ux_draw_ticks, &tl_rf.ux_draw_calls);
    // v3.7.6: Always advance paint epoch on Direct2D UI repaints so Engine 19 InvalidateRectCoalescer
    // never throttles D2D panels/sliders/toolbars below the monitor refresh rate!
    g_inv_coalescer.bump_paint_epoch();
    if (g_live_enabled.load(std::memory_order_relaxed) && g_cfg.accel_ui_d2d_cache) {
        if (g_ui_cache.draw_cached(closure, dc, g_stats, g_cfg.enable_stats)) return;
    }
    g_orig_ux_draw(closure, dc);
}

static void* __fastcall detour_ux_surface_dtor(void* surface, uint32_t flags) {
    g_ui_cache.on_surface_destroy(surface);
    return g_orig_ux_dtor(surface, flags);
}

// v3.7.2 Engine 4: sp_counted_impl_pd<PWLegacyUXWindowSurfaceImpl, sp_ms_deleter>::dispose (0x4784A80)
// Releases cached ID2D1Bitmap before in-place make_shared surface destruction!
static void __fastcall detour_ux_ms_dispose(void* ctrl) {
    if (ctrl) {
        const auto* bytes = reinterpret_cast<const uint8_t*>(ctrl);
        if (bytes[0x18] != 0) {
            g_ui_cache.on_surface_destroy(const_cast<uint8_t*>(bytes + 0x20));
        }
    }
    if (g_orig_ux_ms_dispose) g_orig_ux_ms_dispose(ctrl);
}

static bool patch_ux_ms_dispose_slot(void** slot, void* new_fn) noexcept {
    if (!slot || !new_fn) return false;
    DWORD old_prot = 0;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old_prot)) return false;
    InterlockedExchangePointer(reinterpret_cast<void* volatile*>(slot), new_fn);
    DWORD dummy = 0;
    VirtualProtect(slot, sizeof(void*), old_prot, &dummy);
    return true;
}

static int __fastcall detour_sqlite_open_v2(const char* filename, void** ppDb, int flags, const char* zVfs) {
    if ((flags & 1) == 0) {
        // v2.6: Permanently exclude any writable DB from Engine 18 negative -journal caching!
        g_winaccess_cache.mark_writable_db(filename);
    }
    const int rc = g_orig_sqlite_open(filename, ppDb, flags, zVfs);
    if (rc == 0 && g_live_enabled.load(std::memory_order_relaxed) && g_cfg.accel_sqlite_turbo && ppDb && *ppDb) {
        g_sqlite_turbo.tune_opened_db(filename, *ppDb, flags, g_cfg, g_stats, g_in_db_chunk_open > 0, zVfs);
    }
    return rc;
}

// ============================================================================
// ENGINE 18 DETOUR: SQLite winAccess Negative -journal/-wal Cache (0x143469970)
// ============================================================================
static int __fastcall detour_sqlite_winaccess(void* pVfs, const char* zName, int flags, int* pResOut) {
    if (g_live_enabled.load(std::memory_order_relaxed) && g_cfg.accel_sqlite_winaccess &&
        flags == 0 && zName && pResOut) {
        size_t len = 0;
        if (SQLiteWinAccessNegCache::is_cacheable_journal_or_wal(zName, len)) {
            const uint64_t now_ms = GetTickCount64();
            if (g_winaccess_cache.lookup_negative(zName, len, now_ms)) {
                *pResOut = 0;
                if (g_cfg.enable_stats) {
                    g_stats.sqlite_winaccess_hits.fetch_add(1, std::memory_order_relaxed);
                }
                return 0; // SQLITE_OK
            }
            const int rc = g_orig_sqlite_winaccess(pVfs, zName, flags, pResOut);
            if (rc == 0 && *pResOut == 0) {
                g_winaccess_cache.store_negative(zName, len, now_ms, g_cfg.sqlite_winaccess_ttl_ms);
            }
            if (g_cfg.enable_stats) {
                g_stats.sqlite_winaccess_misses.fetch_add(1, std::memory_order_relaxed);
            }
            return rc;
        }
    }
    return g_orig_sqlite_winaccess(pVfs, zName, flags, pResOut);
}

// ============================================================================
// ENGINE 9 DETOUR: RTDynamicCast Vtable Cache (0x1411444E0)
// ============================================================================
static void __fastcall detour_dyncast_notify_loop(void* self, int32_t target_id) {
    ScopedRbSubTimer rb_sub(&tl_rf.dyncast_ticks, &tl_rf.dyncast_calls);
    if (g_live_enabled.load(std::memory_order_relaxed) && g_cfg.accel_dyncast_cache) {
        if (g_dyncast_cache.run_fast(self, target_id, g_stats, g_cfg.enable_stats)) {
            return;
        }
    }
    g_orig_dyncast_loop(self, target_id);
}

// ============================================================================
// ENGINE 10 DETOUR: Zero-Spill AVX2/SSE4.1 4-Pixel Viewport Bilinear Resampler (0x143424790)
// v2.4: Batches stats per 4096 calls in TLS to eliminate 570M cross-core `lock inc`
// cache-line bounces, and inlines the zero-XMM6..15-spill kernel directly!
// ============================================================================
static void __fastcall detour_viewport_bilinear_4px(
    uint32_t* dst_rgb, uint8_t* dst_alpha, const uint32_t* src_rgb, const uint8_t* src_alpha, const int32_t* coords
) {
    if (g_live_enabled.load(std::memory_order_relaxed) && g_cfg.accel_viewport_bilinear &&
        dst_rgb && dst_alpha && src_rgb && src_alpha && coords) {
        avx2_viewport_bilinear_4px(dst_rgb, dst_alpha, src_rgb, src_alpha, coords);
        if (g_cfg.enable_stats) {
            thread_local uint32_t tl_bilinear_batch = 0;
            if ((++tl_bilinear_batch & 4095u) == 0u) {
                g_stats.bilinear_4px_calls.fetch_add(4096u, std::memory_order_relaxed);
            }
        }
        return;
    }
    g_orig_bilinear_4px(dst_rgb, dst_alpha, src_rgb, src_alpha, coords);
}

// ============================================================================
// ENGINE 47 (v3.5.7) DETOUR: Zero-Spill AVX2/SSE4.1 4px Zoomed-Out Area-Box
// Viewport Resampler (CLIPStudioPaint.exe @ 0x143425180)
// ============================================================================
static void __fastcall detour_viewport_area_box_4px(
    uint32_t*       dst_rgb,
    uint8_t*        dst_alpha,
    const uint32_t* src_rgb,
    const uint8_t*  src_alpha,
    const int32_t*  coords,
    int32_t         box_size
) {
    if (g_live_enabled.load(std::memory_order_relaxed) && g_cfg.accel_viewport_bilinear &&
        dst_rgb && dst_alpha && src_rgb && src_alpha && coords &&
        box_size > 0 && box_size <= 65535) {
        avx2_viewport_area_box_4px(dst_rgb, dst_alpha, src_rgb, src_alpha, coords, box_size);
        if (g_cfg.enable_stats) {
            thread_local uint32_t tl_area_box_batch = 0;
            if ((++tl_area_box_batch & 4095u) == 0u) {
                g_stats.viewport_area_box_4px_calls.fetch_add(4096u, std::memory_order_relaxed);
            }
        }
        return;
    }
    g_orig_viewport_area_box_4px(dst_rgb, dst_alpha, src_rgb, src_alpha, coords, box_size);
}

// ============================================================================
// ENGINE 11 DETOUR: Persistent GDI Scratch DC/DIB + 512-Entry LRU Text Cache (0x141B69C59)
// ============================================================================
static void __fastcall detour_gdi_text_render(
    void* font, void* dst_offscreen, void* pw_str, const int32_t* size_xy, int32_t flags
) {
    ScopedRbSubTimer rb_sub(&tl_rf.gdi_txt_ticks, &tl_rf.gdi_txt_calls);
    ScopedPureUiOverlayOp vp_guard;
    if (g_live_enabled.load(std::memory_order_relaxed) && g_cfg.accel_gdi_text_cache) {
        if (g_gdi_text_cache.render_fast(font, dst_offscreen, pw_str, size_xy, flags, g_stats, g_cfg.enable_stats,
                                         g_cfg.startup_title_tag, kTurboVersionStr)) {
            return;
        }
    }
    g_orig_gdi_text(font, dst_offscreen, pw_str, size_xy, flags);
}

// ============================================================================
// ENGINE 12 DETOURS: Redundant ShowWindow Guard (0x141B50625) + WindowFromPoint Cache (0x141B45090)
// ============================================================================
static void __fastcall detour_show_window_inner(void* pw_win, int32_t visible) {
    if (g_live_enabled.load(std::memory_order_relaxed) && g_cfg.accel_win32_ui_guards && pw_win) {
        HWND hwnd = *reinterpret_cast<HWND*>(reinterpret_cast<uint8_t*>(pw_win) + 0xD0);
        if (!hwnd) return;
        const bool currently_visible = (IsWindowVisible(hwnd) != FALSE);
        if (visible == 0) {
            if (!currently_visible) {
                if (g_cfg.enable_stats) g_stats.show_window_skipped.fetch_add(1, std::memory_order_relaxed);
                return;
            }
        } else {
            const int32_t shown_once = *reinterpret_cast<int32_t*>(reinterpret_cast<uint8_t*>(pw_win) + 0xD8);
            if (currently_visible && shown_once != 0) {
                *reinterpret_cast<int32_t*>(reinterpret_cast<uint8_t*>(pw_win) + 0x124) = 0;
                g_fn_show_window_tail(pw_win);
                if (g_cfg.enable_stats) g_stats.show_window_skipped.fetch_add(1, std::memory_order_relaxed);
                return;
            }
        }
        g_win_pt_cache.invalidate();
    g_temp_loop.invalidate_screen_rect();
        g_cmdbar_groups.invalidate_screen_rect();
        g_brush_size_lock.invalidate_screen_rect();
        notify_csp_cursor_changed();
        if (g_cfg.enable_stats) g_stats.show_window_called.fetch_add(1, std::memory_order_relaxed);
    }
    g_orig_show_window(pw_win, visible);
    if (visible != 0) {
        g_features_panel.sync_if_native_ready();
        if (g_live_enabled.load(std::memory_order_relaxed)) {
            g_expanded_actions.sync_if_native_ready();
            g_file_history.sync_if_native_ready();
            g_redo_recovery.sync_if_native_ready();
        }
    }
}

static void* __fastcall detour_window_from_point(const int32_t* pt) {
    if (g_live_enabled.load(std::memory_order_relaxed) && g_cfg.accel_win32_ui_guards) {
        return g_win_pt_cache.lookup_or_call(pt, g_orig_win_from_pt, g_stats, g_cfg.enable_stats);
    }
    return g_orig_win_from_pt(pt);
}

// Shared overlay cursor override helper for BOTH Engine 12b (SetClassLongPtrW) and Engine 12c (SetCursor).
// Zero-syscall fast path during active brush strokes or when cursor is outside all overlay screen bounds!
static HCURSOR resolve_overlay_desired_cursor(HWND hwnd) noexcept {
    if (!g_live_enabled.load(std::memory_order_relaxed) || !g_cfg.enabled) return nullptr;
    if (!g_temp_loop.is_dragging() && !g_vertical_panel_dock.is_dragging_divider() &&
        !g_smart_fill.is_interacting() &&
        timeline_3d_state().is_brush_down_active()) {
        return nullptr;
    }
    const bool en_tl  = g_cfg_ext.feature_temp_loop != 0;
    const bool en_cb  = g_cfg_ext.exp_command_bar_groups != 0;
    const bool en_bsl = g_cfg_ext.exp_brush_size_lock != 0;
    const bool en_vp  = g_cfg_ext.exp_vertical_panel_dock != 0;
    const bool en_sf  = g_cfg.feature_smart_fill != 0 &&
                        g_cfg_ext.exp_smart_fill_retro_unfill != 0 &&
                        g_smart_fill.has_active_session();
    if (!en_tl && !en_cb && !en_bsl && !en_vp && !en_sf) return nullptr;

    if (en_tl && g_temp_loop.is_dragging()) {
        if (HCURSOR ovr = g_temp_loop.desired_cursor_for_hwnd(hwnd, nullptr)) return ovr;
    }
    if (en_vp && g_vertical_panel_dock.is_dragging_divider()) {
        if (HCURSOR ovr = g_vertical_panel_dock.desired_cursor_for_hwnd(hwnd, nullptr)) return ovr;
    }
    if (en_sf && g_smart_fill.is_interacting()) {
        if (HCURSOR ovr = g_smart_fill.desired_cursor_for_hwnd(hwnd, nullptr)) return ovr;
    }

    POINT spt{};
    if (!GetCursorPos(&spt)) return nullptr;

    if (en_sf) {
        if (HCURSOR ovr = g_smart_fill.desired_cursor_for_hwnd(hwnd, &spt)) return ovr;
    }
    if (en_tl) {
        if (HCURSOR ovr = g_temp_loop.desired_cursor_for_hwnd(hwnd, &spt)) return ovr;
    }
    if (en_cb) {
        if (HCURSOR ovr = g_cmdbar_groups.desired_cursor_for_hwnd(hwnd, &spt)) return ovr;
    }
    if (en_bsl) {
        if (HCURSOR ovr = g_brush_size_lock.desired_cursor_for_hwnd(hwnd, &spt)) return ovr;
    }
    if (en_vp) {
        if (HCURSOR ovr = g_vertical_panel_dock.desired_cursor_for_hwnd(hwnd, &spt)) return ovr;
    }
    return nullptr;
}

// Engine 12b: Redundant SetClassLongPtrW(hwnd, GCLP_HCURSOR, hCursor) Syscall Guard
// Eliminates ~9.7% UI thread time spent in win32u!NtUserSetClassLongPtr during playback/hover!
static ULONG_PTR WINAPI iat_SetClassLongPtrW(HWND hwnd, int nIndex, LONG_PTR dwNewLong) {
    if (nIndex == GCLP_HCURSOR && hwnd &&
        g_live_enabled.load(std::memory_order_relaxed)) {
        if (HCURSOR ovr = resolve_overlay_desired_cursor(hwnd)) {
            dwNewLong = reinterpret_cast<LONG_PTR>(ovr);
        }
        if (g_cfg.accel_win32_ui_guards) {
            static thread_local HWND      t_last_hwnd  = nullptr;
            static thread_local LONG_PTR  t_last_val   = 0;
            static thread_local uint64_t  t_last_epoch = 0;
            static thread_local uint64_t  t_last_ms    = 0;
            const uint64_t epoch = g_csp_cursor_epoch.load(std::memory_order_relaxed);
            const uint64_t now   = GetTickCount64();
            if (hwnd == t_last_hwnd && dwNewLong == t_last_val &&
                epoch == t_last_epoch && (now - t_last_ms) < 1000ULL) {
                if (g_cfg.enable_stats) g_stats.cursor_class_skipped.fetch_add(1, std::memory_order_relaxed);
                return static_cast<ULONG_PTR>(t_last_val);
            }
            const ULONG_PTR prev = g_orig_SetClassLongPtrW(hwnd, nIndex, dwNewLong);
            if (dwNewLong != t_last_val || hwnd != t_last_hwnd) {
                notify_csp_cursor_changed();
            }
            t_last_hwnd  = hwnd;
            t_last_val   = dwNewLong;
            t_last_epoch = g_csp_cursor_epoch.load(std::memory_order_relaxed);
            t_last_ms    = now;
            if (g_cfg.enable_stats) g_stats.cursor_class_called.fetch_add(1, std::memory_order_relaxed);
            return prev;
        }
    }
    const ULONG_PTR ret = g_orig_SetClassLongPtrW(hwnd, nIndex, dwNewLong);
    if (nIndex == GCLP_HCURSOR) notify_csp_cursor_changed();
    return ret;
}

// Engine 12c (v3.7.2): Redundant USER32!SetCursor Syscall Guard (live-measured 12.1% of UI wait samples!)
// NEVER caches nullptr (CSP uses SetCursor(nullptr) to hide the cursor cleanly).
static HCURSOR WINAPI iat_SetCursor(HCURSOR hCursor) {
    if (g_live_enabled.load(std::memory_order_relaxed)) {
        // Override CSP's SetCursor(orig_hCur) that executes 2 instructions after SetClassLongPtrW!
        // Never override nullptr (CSP hides cursor intentionally with SetCursor(nullptr)).
        if (hCursor != nullptr) {
            if (HCURSOR ovr = resolve_overlay_desired_cursor(nullptr)) {
                hCursor = ovr;
            }
        }
        if (g_cfg.accel_win32_ui_guards) {
            static thread_local HCURSOR  t_last_cur   = nullptr;
            static thread_local uint64_t t_last_epoch = 0;
            static thread_local uint64_t t_last_ms    = 0;
            const uint64_t epoch = g_csp_cursor_epoch.load(std::memory_order_relaxed);
            const uint64_t now   = GetTickCount64();
            if (hCursor != nullptr &&
                hCursor == t_last_cur &&
                epoch == t_last_epoch &&
                (now - t_last_ms) < 250ULL) {
                if (g_cfg.enable_stats) g_stats.cursor_class_skipped.fetch_add(1, std::memory_order_relaxed);
                return t_last_cur;
            }
            const HCURSOR prev = g_orig_SetCursor(hCursor);
            if (hCursor != t_last_cur) {
                notify_csp_cursor_changed();
            }
            t_last_cur   = hCursor;
            t_last_epoch = g_csp_cursor_epoch.load(std::memory_order_relaxed);
            t_last_ms    = now;
            if (g_cfg.enable_stats) g_stats.cursor_class_called.fetch_add(1, std::memory_order_relaxed);
            return prev;
        }
    }
    const HCURSOR prev = g_orig_SetCursor(hCursor);
    notify_csp_cursor_changed();
    return prev;
}

// ============================================================================
// ENGINE 11b DETOUR: Persistent GDI memDC + 2048-Entry LRU Text Measure (0x141B6A1F0)
// ============================================================================
static uint64_t __fastcall detour_gdi_text_measure(void* font, void* pw_str, int32_t flags) {
    ScopedRbSubTimer rb_sub(&tl_rf.gdi_txt_ticks, &tl_rf.gdi_txt_calls);
    if (g_live_enabled.load(std::memory_order_relaxed) && g_cfg.accel_gdi_measure_cache) {
        uint64_t packed = 0;
        if (g_gdi_measure_cache.measure_fast(font, pw_str, flags, &packed, g_stats, g_cfg.enable_stats,
                                             g_cfg.startup_title_tag, kTurboVersionStr)) {
            return packed;
        }
    }
    return g_orig_gdi_measure(font, pw_str, flags);
}

// ============================================================================
// ENGINE 13 DETOUR: Zero-Atomic Pointer-Only IsDescendantLayer DFS (0x1422A1100)
// ============================================================================
static int32_t __fastcall detour_is_descendant_layer(void* node, BoostSharedPtr* target_sp) {
    if (g_live_enabled.load(std::memory_order_relaxed) && g_cfg.accel_descendant_dfs) {
        return fast_is_descendant_layer(node, target_sp, g_stats, g_cfg.enable_stats);
    }
    return g_orig_descendant(node, target_sp);
}

// ============================================================================
// ENGINE 14 DETOUR: Lock-Free Work-Stealing ParallelFor (0x1432E4170)
// Replaces CONCRT140::_StructuredTaskCollection::_RunAndWait (31.8% scrub!)
// ============================================================================
static void __fastcall detour_parallel_for(int32_t count, void* boost_fn) {
    const bool track_pfor = (tl_rf.active && !tl_rf.in_pfor && !tl_rf.in_sub);
    uint64_t pfor_t0 = 0;
    if (track_pfor) {
        tl_rf.in_pfor = true;
        g_rb_pfor_mask.store(0u, std::memory_order_relaxed);
        g_rb_pfor_tracking.store(true, std::memory_order_release);
        pfor_t0 = rb_qpc_now();
    }
    struct ScopedPforRbEnd {
        bool     on;
        uint64_t t0;
        uintptr_t invoke_va;
        ~ScopedPforRbEnd() noexcept {
            if (!on) return;
            const uint64_t t1 = rb_qpc_now();
            g_rb_pfor_tracking.store(false, std::memory_order_release);
            const uint32_t m = g_rb_pfor_mask.load(std::memory_order_relaxed);
            tl_rf.in_pfor = false;
            ++tl_rf.pfor_calls;
            const uint64_t dt = (t1 > t0) ? (t1 - t0) : 0ULL;
            if ((m & 1u) && (m & 0xEu))      tl_rf.pfor_mix_ticks  += dt;
            else if (m & 1u)                 tl_rf.pfor_comp_ticks += dt;
            else if (m & 2u)                 tl_rf.pfor_near_ticks += dt;
            else if (m & 4u)                 tl_rf.pfor_bil_ticks  += dt;
            else if (m & 8u)                 tl_rf.pfor_box_ticks  += dt;
            else {
                tl_rf.pfor_oth_ticks  += dt;
                if (invoke_va != 0u) {
                    static const uintptr_t s_exe = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
                    const uint64_t rva = (invoke_va > s_exe) ? static_cast<uint64_t>(invoke_va - s_exe) : 0ULL;
                    if (rva != 0ULL) g_pfor_oth_last_rva.store(rva, std::memory_order_relaxed);
                }
            }
        }
    } pfor_rb_end{ track_pfor, pfor_t0, 0u };
    if (g_live_enabled.load(std::memory_order_relaxed) && g_cfg.accel_parallel_for && boost_fn) {
        if (count <= 0) return;
        const uintptr_t tag = *reinterpret_cast<const uintptr_t*>(boost_fn);
        if (tag == 0) {
            // Empty boost::function -> preserve exact stock bad_function_call path!
            g_orig_parallel_for(count, boost_fn);
            return;
        }
        auto* const vtbl = reinterpret_cast<void* const*>(tag & ~1ULL);
        auto invoke = reinterpret_cast<ParallelForInvokeFn>(vtbl[1]);
        pfor_rb_end.invoke_va = reinterpret_cast<uintptr_t>(invoke);
        void* payload = reinterpret_cast<uint8_t*>(boost_fn) + 8;

        const bool playback_now =
            (g_stats.playback_active_timers.load(std::memory_order_relaxed) > 0) ||
            (g_in_playback_prerender.load(std::memory_order_relaxed) > 0);
        // v3.7.33: NEVER force 2-4 tile brush dabs to single-threaded (eff_threads = 1u)!
        // Live telemetry proved 57.4% (1,800/3,134) of ParallelFor calls were throttled to 1 thread
        // during drawing — making 2-4 tile multi-layer brush dabs 2x-4x SLOWER than Stock CSP's ConcRT!
        // Always parallelize ALL count >= 2 with adaptive burst-warm FastCanvasPool (<0.3us wakeup!),
        // keeping 1 full physical core free for DWM, Wintab input, and CSP's DXGI VBlank thread.
        uint32_t eff_threads = g_cfg.parallel_for_threads;
        if (!playback_now) {
            const uint32_t phys = detect_physical_core_count();
            const uint32_t interactive_cap = (phys > 2u) ? (phys - 1u) : phys;
            if (eff_threads > interactive_cap) eff_threads = interactive_cap;
        }
        bool did_parallel = false;
        if (t_in_composite_or_3d > 0 || t_in_pure_ui_overlay_op > 0) {
            struct ScopedParallelCtx {
                ParallelForInvokeFn orig_invoke;
                void*               orig_payload;
                bool                in_comp;
                bool                in_ov;
            };
            ScopedParallelCtx pctx{ invoke, payload, t_in_composite_or_3d > 0, t_in_pure_ui_overlay_op > 0 };
            auto wrapped_invoke = [](void* p, int32_t idx) {
                auto* ctx = reinterpret_cast<ScopedParallelCtx*>(p);
                if (ctx->in_comp) ++t_in_composite_or_3d;
                if (ctx->in_ov)   ++t_in_pure_ui_overlay_op;
                ctx->orig_invoke(ctx->orig_payload, idx);
                if (ctx->in_ov)   --t_in_pure_ui_overlay_op;
                if (ctx->in_comp) --t_in_composite_or_3d;
            };
            did_parallel = g_fast_canvas_pool.dispatch(count, wrapped_invoke, &pctx, eff_threads);
        } else {
            did_parallel = g_fast_canvas_pool.dispatch(count, invoke, payload, eff_threads);
        }
        if (g_cfg.enable_stats) {
            g_stats.parallel_for_calls.fetch_add(1, std::memory_order_relaxed);
            g_stats.parallel_for_items.fetch_add(static_cast<uint64_t>(count), std::memory_order_relaxed);
            if (!did_parallel && count > 1) {
                g_stats.parallel_for_nested_inline.fetch_add(1, std::memory_order_relaxed);
            }
        }
        return;
    }
    g_orig_parallel_for(count, boost_fn);
}

// ============================================================================
// ENGINE 15 v3 + ENGINE 25 DETOUR: Animation-Safe Composite Tile Cache &
// Lock-Free Direct AVX2 Multi-Layer Tile Renderer (0x14250FF30)
// ============================================================================
static thread_local bool t_ren_b8_bc_zero = false;

static bool try_zero_copy_precache_hit_seh(void* renderer, int32_t frame_int) noexcept {
    if (!renderer) return false;
    using GetLevelFn = BoostSharedPtr*(__fastcall*)(void* mip_chain, BoostSharedPtr* out_sp, int32_t level);
    static GetLevelFn fn_get_level = nullptr;
    if (!fn_get_level) {
        fn_get_level = g_sym_table.helper_fn<GetLevelFn>("CanvasMipChain::GetLevel");
    }
    if (!fn_get_level) return false;
    bool hit = false;
    BoostSharedPtr sp_dst{ nullptr, nullptr };
    __try {
        const auto* r = reinterpret_cast<const uint8_t*>(renderer);
        // Verified in CanvasViewRenderer::LoadPreCachedFrame (0x142508870):
        //   +0x13CC = precache_enabled, +0x13F0 = has_cached_mip, +0x13F4 = cached_mip, +0x90 = cur_mip
        if (*reinterpret_cast<const int32_t*>(r + 0x13CC) == 0) return false;
        const int32_t cur_mip = *reinterpret_cast<const int32_t*>(r + 0x90);
        if (*reinterpret_cast<const uint8_t*>(r + 0x13F0) != 0u &&
            *reinterpret_cast<const int32_t*>(r + 0x13F4) != cur_mip) {
            return false; // Let orig clear stale mip-level pre-cache map
        }
        const auto* head = *reinterpret_cast<const uint8_t* const*>(r + 0x13E0);
        if (!head) return false;
        const uint8_t* node = *reinterpret_cast<const uint8_t* const*>(head + 0x08);
        const uint8_t* cand = head;
        int guard = 0;
        while (node && *(node + 0x19) == 0u && guard < 64) {
            ++guard;
            if (*reinterpret_cast<const int32_t*>(node + 0x20) < frame_int) {
                node = *reinterpret_cast<const uint8_t* const*>(node + 0x10);
            } else {
                cand = node;
                node = *reinterpret_cast<const uint8_t* const*>(node + 0x00);
            }
        }
        if (!cand || cand == head || *(cand + 0x19) != 0u ||
            frame_int < *reinterpret_cast<const int32_t*>(cand + 0x20)) {
            return false;
        }
        const auto* cached_off = *reinterpret_cast<const uint8_t* const*>(cand + 0x28);
        if (!cached_off) return false;

        void* mip_chain = (*reinterpret_cast<const int32_t*>(r + 0x132C) != 0)
            ? *reinterpret_cast<void* const*>(r + 0x38)
            : *reinterpret_cast<void* const*>(r + 0x28);
        if (!mip_chain) return false;
        fn_get_level(mip_chain, &sp_dst, cur_mip);
        if (sp_dst.ptr) {
            const auto* dst_off = reinterpret_cast<const uint8_t*>(sp_dst.ptr);
            const int32_t cw = *reinterpret_cast<const int32_t*>(cached_off + 0x60);
            const int32_t ch = *reinterpret_cast<const int32_t*>(cached_off + 0x64);
            const int32_t dw = *reinterpret_cast<const int32_t*>(dst_off + 0x60);
            const int32_t dh = *reinterpret_cast<const int32_t*>(dst_off + 0x64);
            if (cw > 0 && ch > 0 && cw == dw && ch == dh) {
                hit = true;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        hit = false;
    }
    if (sp_dst.ctrl) {
        release_boost_sp_ctrl_exact(sp_dst.ctrl);
    }
    return hit;
}

static void __fastcall detour_clear_precache(void* renderer) {
    if (renderer) {
        g_last_precache_renderer.store(renderer, std::memory_order_release);
    }
    g_play_start_stats.total_clear_calls.fetch_add(1, std::memory_order_relaxed);
    void* frames[3]{};
    const USHORT n = RtlCaptureStackBackTrace(1, 3, frames, nullptr);
    const uint64_t base = g_exe_base;
    if (base != 0ULL) {
        if (n >= 1 && reinterpret_cast<uintptr_t>(frames[0]) > base) {
            g_play_start_stats.last_clear_caller_rva.store(
                static_cast<uint64_t>(reinterpret_cast<uintptr_t>(frames[0]) - base),
                std::memory_order_relaxed);
        }
        if (n >= 2 && reinterpret_cast<uintptr_t>(frames[1]) > base) {
            g_play_start_stats.last_clear_caller2_rva.store(
                static_cast<uint64_t>(reinterpret_cast<uintptr_t>(frames[1]) - base),
                std::memory_order_relaxed);
        }
    }
    g_orig_clear_precache(renderer);
}

static void __fastcall detour_load_precached_frame(void* renderer, int32_t* out_loaded, int32_t frame_int) {
    if (renderer) {
        g_last_precache_renderer.store(renderer, std::memory_order_release);
    }
    // Zero-copy pre-cache hit skip during PlayStartCmd's pre-render loop:
    // Renderer::RenderPreCacheFrame (0x14250ACF0) returns immediately when *out_loaded != 0 without
    // reading dst_off, so copying all 48 CoW tiles into dst_off on every cached frame is wasted work!
    if (out_loaded &&
        g_in_playback_prerender.load(std::memory_order_relaxed) > 0 &&
        g_live_enabled.load(std::memory_order_relaxed) &&
        g_cfg.accel_composite_cache &&
        try_zero_copy_precache_hit_seh(renderer, frame_int)) {
        *out_loaded = 1;
        g_play_start_stats.total_zc_skips.fetch_add(1, std::memory_order_relaxed);
        if (tl_play_start.active) ++tl_play_start.zc_skips;
        return;
    }
    g_orig_load_precached_frame(renderer, out_loaded, frame_int);
    if (g_in_playback_prerender.load(std::memory_order_relaxed) > 0 && out_loaded) {
        if (*out_loaded != 0) {
            g_play_start_stats.total_load_hits.fetch_add(1, std::memory_order_relaxed);
            if (tl_play_start.active) ++tl_play_start.load_hits;
        } else {
            g_play_start_stats.total_load_misses.fetch_add(1, std::memory_order_relaxed);
            if (tl_play_start.active) ++tl_play_start.load_misses;
        }
    }
}

static void __fastcall detour_render_precache_frame(void* sp_canvas_view, double frame) {
    if (tl_play_start.active) {
        ++tl_play_start.frames;
        if (tl_play_start.t_first_pre == 0ULL) {
            LARGE_INTEGER q{}; QueryPerformanceCounter(&q);
            tl_play_start.t_first_pre = static_cast<uint64_t>(q.QuadPart);
        }
    }
    struct ScopedPreRender {
        ScopedPreRenderPoolWarm pool_warm{ g_live_enabled.load(std::memory_order_relaxed) };
        ScopedPreRender() noexcept {
            g_in_playback_prerender.fetch_add(1, std::memory_order_acq_rel);
            ++t_in_composite_or_3d;
        }
        ~ScopedPreRender() noexcept {
            --t_in_composite_or_3d;
            g_in_playback_prerender.fetch_sub(1, std::memory_order_release);
        }
    } guard;
    g_prerender_frames.fetch_add(1, std::memory_order_relaxed);
    if (std::isfinite(frame)) {
        timeline_3d_state().set_playback_frame(frame);
        timeline_3d_state().touch_frame_activity();
    }
    enforce_mem_pressure(false);
    g_orig_render_precache_frame(sp_canvas_view, frame);
    if (tl_play_start.active) {
        LARGE_INTEGER q{}; QueryPerformanceCounter(&q);
        tl_play_start.t_last_pre_end = static_cast<uint64_t>(q.QuadPart);
    }
}

static void __fastcall detour_composite_stack(
    void*           renderer,
    BoostSharedPtr* sp_root_layer,
    const int32_t*  tile_rect,
    void*           dst_offscreen,
    void*           base_offscreen,
    void*           arg6,
    double          zoom,
    int32_t         fill_bg,
    const uint8_t*  bg_color,
    int32_t         arg10,
    int32_t         arg11,
    int32_t         arg12,
    int32_t         arg13
) {
    rb_mark_pfor_bit(1u);
    ScopedRbSubTimer rb_sub(&tl_rf.top_comp_ticks);
    if (tls_composite_stack_depth() == 0) {
        if (g_in_gpu_vp_cpu_paint_depth.load(std::memory_order_acquire) == 0) {
            g_canvas_content_gen.fetch_add(1, std::memory_order_release);
        } else {
            g_gpu_vp_cpu_paint_composited.store(true, std::memory_order_release);
        }
    }
    if (renderer && tls_composite_stack_depth() == 0 && t_e82_mat_bypass_composite_cache == 0) {
        // EnsureMask's renderer arg (verified 0x1425AC597 -> 0x1425B17FC): latched for Engine 82 PR 1C.
        g_gpu_playback.note_composite_renderer(renderer);
    }
    ++t_in_composite_or_3d;
    const bool prev_b8_zero = t_ren_b8_bc_zero;
    if (renderer) {
        const auto* ren = reinterpret_cast<const uint8_t*>(renderer);
        t_ren_b8_bc_zero = (*reinterpret_cast<const uint32_t*>(ren + 0xB8) == 0u &&
                            *reinterpret_cast<const uint32_t*>(ren + 0xBC) == 0u);
    } else {
        t_ren_b8_bc_zero = false;
    }
    if (g_live_enabled.load(std::memory_order_relaxed) && t_e82_mat_bypass_composite_cache == 0 &&
        (g_cfg.accel_composite_cache || g_cfg.accel_direct_renderer)) {
        const bool is_root_comp = (tls_composite_stack_depth() == 0);
        if (is_root_comp && !timeline_3d_state().is_active_brush_stroke(400ULL)) {
            enforce_mem_pressure(false);
        }
        const bool prerender_now = (g_in_playback_prerender.load(std::memory_order_relaxed) > 0);
        const bool playback_active = (g_stats.playback_active_timers.load(std::memory_order_relaxed) > 0) || prerender_now;
        const bool allow_cache_store = !g_mem_pressure.pause_comp_cache();
        const bool force_lz4 = g_mem_pressure.under_pressure();
        bool tile_hit = false;
        g_comp_cache.run(
            g_orig_composite_stack,
            renderer, sp_root_layer, tile_rect, dst_offscreen, base_offscreen, arg6, zoom,
            fill_bg, bg_color, arg10, arg11, arg12, arg13,
            g_cfg.accel_composite_cache, g_cfg.composite_cache_lz4, playback_active,
            g_cfg.composite_cache_3d_scrub, false /* panning folder cache removed v3.7.4 */, g_cfg.accel_direct_renderer,
            g_stats, g_cfg.enable_stats, g_cfg_ext.exp_brush_draw_turbo, allow_cache_store, force_lz4,
            (prerender_now && is_root_comp) ? &tile_hit : nullptr,
            prerender_now
        );
        if (prerender_now && is_root_comp) {
            if (tile_hit) g_prerender_tile_hits.fetch_add(1, std::memory_order_relaxed);
            else          g_prerender_tile_misses.fetch_add(1, std::memory_order_relaxed);
        }
        t_ren_b8_bc_zero = prev_b8_zero;
        --t_in_composite_or_3d;
        return;
    }
    int& t_depth = tls_composite_stack_depth();
    ++t_depth;
    g_orig_composite_stack(
        renderer, sp_root_layer, tile_rect, dst_offscreen, base_offscreen, arg6, zoom,
        fill_bg, bg_color, arg10, arg11, arg12, arg13
    );
    --t_depth;
    t_ren_b8_bc_zero = prev_b8_zero;
    --t_in_composite_or_3d;
}

// ============================================================================
// ENGINE 10b DETOUR: Zero-Spill AVX2/SSE4.1 Bilinear4_Helper (0x14343CB20)
// ============================================================================
static __m128i __fastcall detour_bilinear4_helper(
    const __m128i* pixels_ptr,
    const __m128i* w1_ptr,
    const __m128i* w2_ptr,
    float          total_weight
) {
    if (g_live_enabled.load(std::memory_order_relaxed) && g_cfg.accel_bilinear4_helper &&
        pixels_ptr && w1_ptr && w2_ptr) {
        if (g_cfg.enable_stats) {
            thread_local uint32_t tl_b4h_batch = 0;
            if ((++tl_b4h_batch & 4095u) == 0u) {
                g_stats.bilinear4_helper_calls.fetch_add(4096u, std::memory_order_relaxed);
            }
        }
        return avx2_bilinear4_helper(pixels_ptr, w1_ptr, w2_ptr, total_weight);
    }
    return g_orig_bilinear4_helper(pixels_ptr, w1_ptr, w2_ptr, total_weight);
}

// ============================================================================
// ENGINE 16 DETOUR: Tile-Coherent Scanline & Bresenham Alpha-Zero (0x1433CE760)
// ============================================================================
static void __fastcall detour_draw_line_alpha_zero(
    uint8_t*       lock,
    int32_t        x0,
    int32_t        y0,
    int32_t        x1,
    int32_t        y1,
    const int32_t* clip_rect
) {
    ScopedPureUiOverlayOp vp_guard;
    if (g_live_enabled.load(std::memory_order_relaxed) && g_cfg.accel_line_alpha_zero &&
        lock && clip_rect && g_fn_lock_seek) {
        const uint64_t px = fast_draw_line_alpha_zero(lock, x0, y0, x1, y1, clip_rect, g_fn_lock_seek);
        if (g_cfg.enable_stats) {
            thread_local uint32_t tl_line_calls = 0;
            thread_local uint64_t tl_line_px    = 0;
            ++tl_line_calls;
            tl_line_px += px;
            if ((tl_line_calls & 255u) == 0u) {
                g_stats.line_alpha_zero_calls.fetch_add(256u, std::memory_order_relaxed);
                g_stats.line_alpha_zero_pixels.fetch_add(tl_line_px, std::memory_order_relaxed);
                tl_line_px = 0;
            }
        }
        return;
    }
    g_orig_line_alpha_zero(lock, x0, y0, x1, y1, clip_rect);
}

// ============================================================================
// ENGINE 17 DETOURS: Single-BitBlt Batched Screen Blit (0x141B443A0 + GDI32 IAT)
// ============================================================================
static int WINAPI iat_StretchDIBits(
    HDC hdc, int xDest, int yDest, int DestWidth, int DestHeight,
    int xSrc, int ySrc, int SrcWidth, int SrcHeight,
    const VOID* lpBits, const BITMAPINFO* lpbmi, UINT iUsage, DWORD rop
) {
    if (ScreenBlitBatcher::stage_tile_if_eligible(
            hdc, xDest, yDest, DestWidth, DestHeight, xSrc, ySrc, SrcWidth, SrcHeight,
            lpBits, lpbmi, iUsage, rop, g_stats, g_cfg.enable_stats)) {
        return SrcHeight;
    }
    return g_orig_StretchDIBits(hdc, xDest, yDest, DestWidth, DestHeight,
                                xSrc, ySrc, SrcWidth, SrcHeight, lpBits, lpbmi, iUsage, rop);
}

struct TlsDockedPanelClip {
    HDC  hdc   = nullptr;
    RECT rcs[8]{};
    int  count = 0;
};

static inline TlsDockedPanelClip& tls_docked_panel_clip() noexcept {
    static thread_local TlsDockedPanelClip c{};
    return c;
}

struct ScopedDockedPanelClip {
    HDC                hdc_      = nullptr;
    int                saved_dc_ = 0;
    TlsDockedPanelClip prev_{};

    ScopedDockedPanelClip(
        void*          dc_wrapper,
        const int32_t* dst_pt,
        const int32_t* size_wh,
        TurboStats&    stats,
        bool           track
    ) noexcept {
        if (!dc_wrapper) return;
        HDC hdc = *reinterpret_cast<HDC*>(reinterpret_cast<uint8_t*>(dc_wrapper) + 8);
        auto* os_win = *reinterpret_cast<uint8_t* const*>(reinterpret_cast<const uint8_t*>(dc_wrapper) + 0x50);
        if (!hdc || !os_win) return;
        HWND blit_hwnd = *reinterpret_cast<HWND const*>(os_win + 0xD0);

        RECT hit_rcs[8]{};
        int  hit_n = 0;
        bool any_docked = false;
        auto check_panel = [&](const RECT& prc) {
            any_docked = true;
            if (dst_pt && size_wh && size_wh[0] > 0 && size_wh[1] > 0) {
                const int32_t bx0 = dst_pt[0];
                const int32_t by0 = dst_pt[1];
                const int32_t bx1 = bx0 + size_wh[0];
                const int32_t by1 = by0 + size_wh[1];
                if (bx1 <= prc.left || bx0 >= prc.right || by1 <= prc.top || by0 >= prc.bottom) {
                    return;
                }
            }
            if (hit_n < 8) hit_rcs[hit_n++] = prc;
        };

        RECT prc{};
        if (g_features_panel.get_docked_clip_rect(blit_hwnd, prc))       check_panel(prc);
        if (g_expanded_actions.get_docked_clip_rect(blit_hwnd, prc))     check_panel(prc);
        if (g_expanded_actions.get_my_actions_clip_rect(blit_hwnd, prc)) check_panel(prc);
        if (g_file_history.get_docked_clip_rect(blit_hwnd, prc))         check_panel(prc);
        if (g_redo_recovery.get_docked_clip_rect(blit_hwnd, prc))        check_panel(prc);
        if (hit_n == 0) {
            if (any_docked && track) stats.panel_clip_skips.fetch_add(1, std::memory_order_relaxed);
            return;
        }

        saved_dc_ = SaveDC(hdc);
        if (saved_dc_ == 0) return;
        hdc_ = hdc;
        auto& cur = tls_docked_panel_clip();
        prev_     = cur;
        cur.hdc   = hdc;
        cur.count = hit_n;
        for (int i = 0; i < hit_n; ++i) {
            cur.rcs[i] = hit_rcs[i];
            ExcludeClipRect(hdc, hit_rcs[i].left, hit_rcs[i].top, hit_rcs[i].right, hit_rcs[i].bottom);
        }
    }

    ~ScopedDockedPanelClip() noexcept {
        if (saved_dc_ != 0 && hdc_) {
            tls_docked_panel_clip() = prev_;
            RestoreDC(hdc_, saved_dc_);
        }
    }
};

static int WINAPI iat_SelectClipRgn(HDC hdc, HRGN hrgn) {
    auto& st = ScreenBlitBatcher::tls();
    if (st.active && hdc == st.target_hdc && st.tile_count > 0) {
        // Flush staged tiles BEFORE clip region changes or clears (100% exact child-window clipping!)
        st.flush(g_stats, g_cfg.enable_stats);
    }
    const int ret = g_orig_SelectClipRgn(hdc, hrgn);
    {
        const auto& pc = tls_docked_panel_clip();
        if (pc.count > 0 && hdc == pc.hdc) {
            for (int i = 0; i < pc.count; ++i) {
                ExcludeClipRect(hdc, pc.rcs[i].left, pc.rcs[i].top, pc.rcs[i].right, pc.rcs[i].bottom);
            }
        }
    }
    return ret;
}

static void __fastcall detour_screen_blit(
    void*          dc_wrapper,
    const int32_t* dst_pt,
    void*          offscreen,
    const int32_t* src_pt,
    const int32_t* size_wh,
    double         scale
) {
    ScopedPureUiOverlayOp vp_guard;
    const bool is_canvas_blit = (size_wh && size_wh[0] >= 128 && size_wh[1] >= 128);
    // v3.7.27: Read HWND directly from [dc_wrapper+0x50]+0xD0 (0 syscalls; fallback WindowFromDC only if null!)
    HDC  blit_hdc  = nullptr;
    HWND blit_hwnd = nullptr;
    if (dc_wrapper) {
        const auto* dc_bytes = reinterpret_cast<const uint8_t*>(dc_wrapper);
        blit_hdc = *reinterpret_cast<HDC const*>(dc_bytes + 0x08);
        const auto* os_win = *reinterpret_cast<const uint8_t* const*>(dc_bytes + 0x50);
        if (os_win) {
            blit_hwnd = *reinterpret_cast<HWND const*>(os_win + 0xD0);
        }
        if (!blit_hwnd && blit_hdc) {
            blit_hwnd = WindowFromDC(blit_hdc);
        }
    }
    // v3.7.57 FIX: Only CSP's primary top-level frame HWND can ever be treated as the main canvas
    // presenter target. Modal dialogs >= 512x512 (Preferences, Shortcut Settings, New Canvas, etc.)
    // have GW_OWNER == main_hwnd; previously they passed is_large_canvas_blit and ping-ponged
    // D3D11/DirectComposition attach/detach against the main window (causing violent flicker!).
    HWND known_main_hw = reinterpret_cast<HWND>(static_cast<uintptr_t>(g_stats.main_hwnd_seen.load(std::memory_order_relaxed)));
    if (known_main_hw && !IsWindow(known_main_hw)) known_main_hw = nullptr;
    bool is_primary_frame_hwnd = false;
    if (blit_hwnd) {
        if (known_main_hw) {
            is_primary_frame_hwnd = (blit_hwnd == known_main_hw);
        } else {
            is_primary_frame_hwnd = is_d3d11_eligible_primary_window(
                blit_hwnd, nullptr,
                GetWindowLongPtrW(blit_hwnd, GWL_STYLE),
                GetWindowLongPtrW(blit_hwnd, GWL_EXSTYLE),
                GetWindow(blit_hwnd, GW_OWNER));
        }
    }
    const bool is_large_canvas_blit = is_primary_frame_hwnd && (size_wh && size_wh[0] >= 512 && size_wh[1] >= 512);
    const bool is_tracked_canvas_hwnd =
        is_primary_frame_hwnd &&
        (blit_hwnd != nullptr &&
         blit_hwnd == reinterpret_cast<HWND>(g_canvas_last_blit_hwnd.load(std::memory_order_relaxed)));
    // Always track the primary canvas window's backing offscreen and PWWindow* regardless of exp_viewport_d3d11_flip
    // (even on small first blits after hot-reload) so Engine 82 & Smart Fill recognize the main view when E72 is OFF.
    if (is_primary_frame_hwnd && dc_wrapper && blit_hwnd) {
        const auto* os_win = *reinterpret_cast<const uint8_t* const*>(reinterpret_cast<const uint8_t*>(dc_wrapper) + 0x50);
        if (os_win) {
            void* const pw_win = *reinterpret_cast<void* const*>(os_win + 0xC8);
            if (pw_win) {
                g_main_pw_window.store(pw_win, std::memory_order_release);
                g_main_pw_os_window.store(const_cast<uint8_t*>(os_win), std::memory_order_release);
                g_main_pw_hwnd.store(blit_hwnd, std::memory_order_release);
            }
        }
    }
    if (offscreen && is_primary_frame_hwnd &&
        (is_large_canvas_blit || is_tracked_canvas_hwnd ||
         g_last_window_backing_off.load(std::memory_order_relaxed) == nullptr)) {
        g_last_window_backing_off.store(offscreen, std::memory_order_release);
    }
    LARGE_INTEGER blit_t0{};
    if (is_large_canvas_blit || is_tracked_canvas_hwnd) {
        QueryPerformanceCounter(&blit_t0);
        if (g_pacer_last_paint_start_qpc.load(std::memory_order_relaxed) == 0ULL) {
            g_pacer_last_paint_start_qpc.store(static_cast<uint64_t>(blit_t0.QuadPart), std::memory_order_relaxed);
        }
    }
    // v3.7.38: Snapshot & reset CSP-originated canvas dirty bbox for Engine 71v2 screen-sync check!
    bool csp_dirty_covers_blit = false;
    if ((is_tracked_canvas_hwnd || is_large_canvas_blit) && dst_pt && size_wh && size_wh[0] > 0 && size_wh[1] > 0) {
        if (g_csp_dirty_valid.exchange(false, std::memory_order_acquire)) {
            const int32_t dx0 = g_csp_dirty_x0.load(std::memory_order_relaxed);
            const int32_t dy0 = g_csp_dirty_y0.load(std::memory_order_relaxed);
            const int32_t dx1 = g_csp_dirty_x1.load(std::memory_order_relaxed);
            const int32_t dy1 = g_csp_dirty_y1.load(std::memory_order_relaxed);
            const int32_t bx0 = dst_pt[0];
            const int32_t by0 = dst_pt[1];
            const int32_t bx1 = bx0 + size_wh[0];
            const int32_t by1 = by0 + size_wh[1];
            if (dx0 <= bx0 + 2 && dy0 <= by0 + 2 && dx1 >= bx1 - 2 && dy1 >= by1 - 2) {
                csp_dirty_covers_blit = true;
            }
        }
    }
    if (is_large_canvas_blit) {
        g_canvas_last_blit_w.store(size_wh[0], std::memory_order_relaxed);
        g_canvas_last_blit_h.store(size_wh[1], std::memory_order_relaxed);
    }
    if (is_canvas_blit && blit_hwnd && size_wh) {
        if (is_large_canvas_blit) {
            const uintptr_t prev_h = g_canvas_last_blit_hwnd.exchange(
                reinterpret_cast<uintptr_t>(blit_hwnd), std::memory_order_relaxed);
            g_canvas_blit_tid.store(GetCurrentThreadId(), std::memory_order_relaxed);
            if (prev_h != reinterpret_cast<uintptr_t>(blit_hwnd)) {
                const uint32_t hz = g_smooth_viewport.refresh_monitor_hz(blit_hwnd);
                g_pacer_cached_mon_hz.store(clamp_monitor_refresh_hz(hz), std::memory_order_relaxed);
            }
            if (dst_pt) {
                g_layer_select_popup.note_canvas_viewport(blit_hwnd, dst_pt[0], dst_pt[1], size_wh[0], size_wh[1]);
            }
        }
        g_playback_scrub.note_canvas_blit_hwnd(blit_hwnd, size_wh[0], size_wh[1], g_features_panel.panel_hwnd());
        g_redo_recovery.note_canvas_hwnd(blit_hwnd);
    }
    const bool has_blit_rc = (dst_pt != nullptr && size_wh != nullptr && size_wh[0] > 0 && size_wh[1] > 0);
    const int64_t blit_area_px = has_blit_rc
        ? (static_cast<int64_t>(size_wh[0]) * static_cast<int64_t>(size_wh[1]))
        : 0LL;
    if (has_blit_rc && (is_large_canvas_blit || is_tracked_canvas_hwnd)) {
        auto* dst_arr = (blit_area_px >= 1500000LL) ? g_last_full_rect : g_last_med_rect;
        dst_arr[0].store(dst_pt[0], std::memory_order_relaxed);
        dst_arr[1].store(dst_pt[1], std::memory_order_relaxed);
        dst_arr[2].store(size_wh[0], std::memory_order_relaxed);
        dst_arr[3].store(size_wh[1], std::memory_order_relaxed);
        if (is_large_canvas_blit && blit_area_px >= 1000000LL) {
            g_last_canvas_vp_rc[0].store(dst_pt[0], std::memory_order_relaxed);
            g_last_canvas_vp_rc[1].store(dst_pt[1], std::memory_order_relaxed);
            g_last_canvas_vp_rc[2].store(dst_pt[0] + size_wh[0], std::memory_order_relaxed);
            g_last_canvas_vp_rc[3].store(dst_pt[1] + size_wh[1], std::memory_order_relaxed);
        }
    }
    const bool live_entry = g_live_enabled.load(std::memory_order_relaxed);
    TopDownFrameRec td_snap{};
    td_snap.live_on    = live_entry ? 1u : 0u;
    td_snap.e69_driven = tl_e69_paint_active ? 1u : 0u;
    if (has_blit_rc) {
        td_snap.rx = dst_pt[0];
        td_snap.ry = dst_pt[1];
        td_snap.rw = size_wh[0];
        td_snap.rh = size_wh[1];
    }
    if ((is_large_canvas_blit || is_tracked_canvas_hwnd) && tl_rf.active) {
        g_wmpaint_sampler.set_in_wmpaint(false);
        const uint64_t b0 = static_cast<uint64_t>(blit_t0.QuadPart);
        ULONG64 end_cyc = 0ULL;
        if (tl_rf.entry_cyc != 0ULL) {
            QueryThreadCycleTime(GetCurrentThread(), &end_cyc);
        }
        if (b0 > tl_rf.entry_qpc) {
            const uint64_t dt = b0 - tl_rf.entry_qpc;
            const uint64_t r_tot = rb_qpc_to_us(dt);
            const uint64_t r_pf  = rb_qpc_to_us(tl_rf.pfor_comp_ticks + tl_rf.pfor_near_ticks + tl_rf.pfor_bil_ticks +
                                                tl_rf.pfor_box_ticks  + tl_rf.pfor_mix_ticks  + tl_rf.pfor_oth_ticks);
            const uint64_t r_clr = rb_qpc_to_us(tl_rf.clear_ticks);
            const uint64_t r_cmp = rb_qpc_to_us(tl_rf.comprect_ticks);
            const uint64_t r_fil = rb_qpc_to_us(tl_rf.fill_ticks);
            const uint64_t r_cpy = rb_qpc_to_us(tl_rf.copy_ticks);
            const uint64_t r_ov  = rb_qpc_to_us(tl_rf.overlay_ticks);
            const uint64_t r_acc = r_pf + rb_qpc_to_us(tl_rf.top_comp_ticks + tl_rf.top_vp_ticks +
                                                       tl_rf.bil_off_ticks  + tl_rf.area_off_ticks) +
                                   r_clr + r_cmp + r_fil + r_cpy + r_ov;
            td_snap.render_us  = static_cast<uint32_t>(std::min<uint64_t>(r_tot, 999999ULL));
            td_snap.render_cpu = (end_cyc > tl_rf.entry_cyc)
                ? static_cast<uint32_t>(std::min<uint64_t>((end_cyc - tl_rf.entry_cyc) / 4500ULL, 999999ULL)) : 0u;
            td_snap.pfor_c     = static_cast<uint16_t>(std::min<uint32_t>(tl_rf.pfor_calls, 65535u));
            td_snap.mt_clr_us  = static_cast<uint32_t>(std::min<uint64_t>(r_clr, 999999ULL));
            td_snap.mt_cmpr_us = static_cast<uint32_t>(std::min<uint64_t>(r_cmp, 999999ULL));
            td_snap.mt_fill_us = static_cast<uint32_t>(std::min<uint64_t>(r_fil, 999999ULL));
            td_snap.mt_copy_us = static_cast<uint32_t>(std::min<uint64_t>(r_cpy, 999999ULL));
            td_snap.ov_us      = static_cast<uint32_t>(std::min<uint64_t>(r_ov,  999999ULL));
            td_snap.resid_us   = (r_tot > r_acc) ? static_cast<uint32_t>(std::min<uint64_t>(r_tot - r_acc, 999999ULL)) : 0u;
            // v3.7.40: Strictly filter Turbo-ON render breakdown so stock_off A/B toggles never pollute averages!
            if (live_entry && g_stats.playback_active_timers.load(std::memory_order_relaxed) == 0) {
                const uint64_t eh = g_stats.comp_cache_hits.load(std::memory_order_relaxed);
                const uint64_t em = g_stats.comp_cache_misses.load(std::memory_order_relaxed);
                rb_commit_bucket(0, dt, tl_rf, eh, em, end_cyc);
                if (blit_area_px >= 1500000LL) {
                    rb_commit_bucket(1, dt, tl_rf, eh, em, end_cyc);
                }
            }
        }
        tl_rf.active = false;
        g_fast_canvas_pool.set_in_frame(false);
    }
    const RECT blit_rc = has_blit_rc
        ? RECT{ dst_pt[0], dst_pt[1], dst_pt[0] + size_wh[0], dst_pt[1] + size_wh[1] }
        : RECT{};
    // Engine 83 PR 2: render + present the GPU Timeline for this paint (UI thread). e83_layer_bits feeds
    // plan_gdi_blit's presented_layer_mask (I5 / P1-7). The done-guard is constructed BEFORE paint_notify so it is
    // destroyed AFTER the GDI blit AND the HDC overlays: a settling handoff unmounts only once GDI is fresh (P0-4 b).
    TimelineGpu::WindowBlit e83_blit{};
    e83_blit.hwnd    = blit_hwnd;
    e83_blit.rc      = blit_rc;
    e83_blit.has_rc  = has_blit_rc;
    e83_blit.scale   = scale;
    e83_blit.backing = offscreen;
    if (has_blit_rc && src_pt) e83_blit.src_off = POINT{ src_pt[0] - dst_pt[0], src_pt[1] - dst_pt[1] };
    const bool e83_presented = g_timeline_gpu.engaged() &&
                               GetCurrentThreadId() == g_canvas_blit_tid.load(std::memory_order_relaxed) &&
                               g_timeline_gpu.on_window_blit(e83_blit);
    const uint32_t e83_layer_bits = e83_presented ? composition_layer_bit(CompositionLayer::Timeline) : 0u;
    struct ScopedE83BlitDone {
        const TimelineGpu::WindowBlit* b;
        ~ScopedE83BlitDone() noexcept {
            if (GetCurrentThreadId() == g_canvas_blit_tid.load(std::memory_order_relaxed)) g_timeline_gpu.on_window_blit_done(*b);
        }
    } e83_blit_done{ &e83_blit };
    struct ScopedPaintNotify {
        bool canvas;
        bool large_canvas;
        bool tracked_canvas_hwnd;
        bool live_at_start;
        bool skip_gdi_overlays;
        bool skip_canvas_overlays;
        int64_t t0_qpc;
        int64_t area_px;
        HDC  hdc;
        HWND hwnd;
        bool has_rc;
        RECT rc;
        TopDownFrameRec td;
        bool td_has_probe;
        ~ScopedPaintNotify() noexcept {
            if (!skip_gdi_overlays) {
                const bool ovr_live = g_live_enabled.load(std::memory_order_relaxed) && g_cfg.enabled;
                if (!skip_canvas_overlays && (canvas || tracked_canvas_hwnd) && hdc) {
                    if (ovr_live && (large_canvas || tracked_canvas_hwnd)) g_smart_fill.draw_overlay(hdc, hwnd);
                    g_playback_scrub.draw_hud_pill(hdc, hwnd, g_cfg, g_cfg_ext);
                    if (ovr_live) g_redo_recovery.draw_hud_pill(hdc, hwnd, g_cfg_ext);
                }
                if (hdc && hwnd) {
                    g_temp_loop.draw_ruler_overlay(hdc, hwnd, has_rc ? &rc : nullptr, g_cfg, g_cfg_ext);
                    g_cmdbar_groups.draw_overlay(hdc, hwnd, has_rc ? &rc : nullptr, current_cmdbar_groups_cfg());
                    g_brush_size_lock.draw_overlay(
                        hdc, hwnd, has_rc ? &rc : nullptr,
                        ovr_live && g_cfg_ext.exp_brush_size_lock);
                    g_vertical_panel_dock.draw_divider_overlay(
                        hdc, hwnd, has_rc ? &rc : nullptr,
                        ovr_live && g_cfg_ext.exp_vertical_panel_dock);
                }
            }
            if (hdc && hwnd) {
                // Flush pending docked/floating panel resize paint RIGHT AFTER host ScreenBlit completes
                // (eliminates window-edge flicker during live resize drags!).
                g_features_panel.flush_pending_resize_paint(hwnd);
                g_expanded_actions.flush_pending_resize_paint(hwnd);
                g_file_history.flush_pending_resize_paint(hwnd);
                g_redo_recovery.flush_pending_resize_paint(hwnd);
            }
            g_inv_coalescer.bump_paint_epoch_for(hwnd);
            if (canvas || tracked_canvas_hwnd) {
                static int64_t s_freq = []() noexcept {
                    LARGE_INTEGER f{};
                    QueryPerformanceFrequency(&f);
                    return (f.QuadPart > 0) ? f.QuadPart : 10000000LL;
                }();
                LARGE_INTEGER li{};
                QueryPerformanceCounter(&li);
                const uint64_t now_qpc = static_cast<uint64_t>(li.QuadPart);
                if (canvas) {
                    g_last_canvas_blit_qpc.store(now_qpc, std::memory_order_relaxed);
                    g_smooth_viewport.notify_canvas_frame_presented();
                }
                if (tracked_canvas_hwnd || large_canvas) {
                    g_pacer_last_paint_end_qpc.store(now_qpc, std::memory_order_release);
                    g_pacer_dirty_pending.store(false, std::memory_order_release);
                    const uint64_t first_dirty = g_pacer_first_dirty_qpc.exchange(0, std::memory_order_relaxed);
                    const uint64_t first_input = g_pacer_first_input_qpc.exchange(0, std::memory_order_relaxed);
                    const uint64_t fi_cyc      = g_pacer_first_input_cyc.exchange(0, std::memory_order_relaxed);
                    const uint64_t fd_cyc      = g_pacer_first_dirty_cyc.exchange(0, std::memory_order_relaxed);
                    const uint32_t in_msgs_n   = g_pacer_msgs_before_dirty.exchange(0, std::memory_order_relaxed);
                    const uint64_t paint_entry = g_pacer_wmpaint_entry_qpc.exchange(0, std::memory_order_relaxed);
                    const uint64_t any_prev = g_any_canvas_prev_end_qpc.exchange(now_qpc, std::memory_order_relaxed);
                    if (any_prev > 0 && now_qpc > any_prev &&
                        g_stats.playback_active_timers.load(std::memory_order_relaxed) == 0) {
                        const int64_t any_gap_us = (static_cast<int64_t>(now_qpc - any_prev) * 1000000LL) / s_freq;
                        if (any_gap_us > 0 && any_gap_us <= 150000LL) {
                            g_any_canvas_nonpb_intervals.fetch_add(1, std::memory_order_relaxed);
                            g_any_canvas_nonpb_us_sum.fetch_add(static_cast<uint64_t>(any_gap_us), std::memory_order_relaxed);
                            const uint32_t aslot = g_any_gap_ring_wr.fetch_add(1, std::memory_order_relaxed) & (kNonPbRingSize - 1u);
                            g_any_gap_ring[aslot].store(static_cast<uint32_t>(any_gap_us), std::memory_order_relaxed);
                            // 4-stage microsecond breakdown (v3.7.40: strictly Turbo-ON so stock_off A/B toggles never pollute!)
                            if (t0_qpc > 0 && static_cast<uint64_t>(t0_qpc) >= any_prev) {
                                const uint64_t t0_u = static_cast<uint64_t>(t0_qpc);
                                const uint64_t fd = (first_dirty >= any_prev && first_dirty <= t0_u) ? first_dirty : any_prev;
                                const uint64_t fi = (first_input >= any_prev && first_input <= fd) ? first_input : fd;
                                const uint64_t pe = (paint_entry >= fd && paint_entry <= t0_u) ? paint_entry : fd;
                                const uint64_t idle_us    = ((fd - any_prev) * 1000000ULL) / static_cast<uint64_t>(s_freq);
                                const uint64_t wait_in_u  = ((fi - any_prev) * 1000000ULL) / static_cast<uint64_t>(s_freq);
                                const uint64_t proc_in_u  = ((fd - fi)       * 1000000ULL) / static_cast<uint64_t>(s_freq);
                                const uint64_t proc_cpu_u = (fi_cyc > 0ULL && fd_cyc > fi_cyc && first_input >= any_prev && first_input <= fd)
                                    ? std::min<uint64_t>((fd_cyc - fi_cyc) / 4500ULL, proc_in_u) : 0ULL;
                                const uint64_t wait_us    = ((pe - fd) * 1000000ULL) / static_cast<uint64_t>(s_freq);
                                const uint64_t render_us  = ((t0_u - pe) * 1000000ULL) / static_cast<uint64_t>(s_freq);
                                const uint64_t blit_us    = (now_qpc > t0_u) ? (((now_qpc - t0_u) * 1000000ULL) / static_cast<uint64_t>(s_freq)) : 0ULL;
                                td.wait_in_us = static_cast<uint32_t>(std::min<uint64_t>(wait_in_u, 999999ULL));
                                td.proc_in_us = static_cast<uint32_t>(std::min<uint64_t>(proc_in_u, 999999ULL));
                                td.wait_p_us  = static_cast<uint32_t>(std::min<uint64_t>(wait_us,   999999ULL));
                                if (td.render_us == 0u) td.render_us = static_cast<uint32_t>(std::min<uint64_t>(render_us, 999999ULL));
                                td.blit_us    = static_cast<uint32_t>(std::min<uint64_t>(blit_us,   999999ULL));
                                if (live_at_start) {
                                    g_stage_samples.fetch_add(1, std::memory_order_relaxed);
                                    g_stage_idle_us_sum.fetch_add(idle_us, std::memory_order_relaxed);
                                    g_stage_wait_us_sum.fetch_add(wait_us, std::memory_order_relaxed);
                                    g_stage_render_us_sum.fetch_add(render_us, std::memory_order_relaxed);
                                    g_stage_blit_us_sum.fetch_add(blit_us, std::memory_order_relaxed);
                                    auto& sb = (area_px >= 1500000LL) ? g_split_full : g_split_med;
                                    sb.n.fetch_add(1, std::memory_order_relaxed);
                                    sb.wait_in_us.fetch_add(wait_in_u, std::memory_order_relaxed);
                                    sb.proc_in_us.fetch_add(proc_in_u, std::memory_order_relaxed);
                                    sb.proc_in_cpu_us.fetch_add(proc_cpu_u, std::memory_order_relaxed);
                                    sb.wait_paint_us.fetch_add(wait_us, std::memory_order_relaxed);
                                    sb.render_us.fetch_add(render_us, std::memory_order_relaxed);
                                    sb.blit_us.fetch_add(blit_us, std::memory_order_relaxed);
                                    sb.in_msgs.fetch_add(in_msgs_n, std::memory_order_relaxed);
                                    sb.gap_us.fetch_add(static_cast<uint64_t>(any_gap_us), std::memory_order_relaxed);
                                    if (any_gap_us > 10000LL) {
                                        auto& sl = (area_px >= 1500000LL) ? g_slow_full : g_slow_med;
                                        sl.n.fetch_add(1, std::memory_order_relaxed);
                                        sl.wait_in_us.fetch_add(wait_in_u, std::memory_order_relaxed);
                                        sl.proc_in_us.fetch_add(proc_in_u, std::memory_order_relaxed);
                                        sl.proc_in_cpu_us.fetch_add(proc_cpu_u, std::memory_order_relaxed);
                                        sl.wait_paint_us.fetch_add(wait_us, std::memory_order_relaxed);
                                        sl.render_us.fetch_add(render_us, std::memory_order_relaxed);
                                        sl.blit_us.fetch_add(blit_us, std::memory_order_relaxed);
                                        sl.in_msgs.fetch_add(in_msgs_n, std::memory_order_relaxed);
                                        sl.gap_us.fetch_add(static_cast<uint64_t>(any_gap_us), std::memory_order_relaxed);
                                    }
                                    if (area_px >= 1500000LL) {
                                        g_full_stage_samples.fetch_add(1, std::memory_order_relaxed);
                                        g_full_stage_idle_us_sum.fetch_add(idle_us, std::memory_order_relaxed);
                                        g_full_stage_wait_us_sum.fetch_add(wait_us, std::memory_order_relaxed);
                                        g_full_stage_render_us_sum.fetch_add(render_us, std::memory_order_relaxed);
                                        g_full_stage_blit_us_sum.fetch_add(blit_us, std::memory_order_relaxed);
                                    }
                                }
                            }
                        }
                    }
                    // v3.7.42: Record every primary-window output frame into Top-Down Flight Recorder!
                    if (g_stats.playback_active_timers.load(std::memory_order_relaxed) == 0) {
                        td.t_end_qpc = now_qpc;
                        td.dt_us = (any_prev > 0 && now_qpc > any_prev)
                            ? static_cast<uint32_t>(std::min<int64_t>(((static_cast<int64_t>(now_qpc - any_prev) * 1000000LL) / s_freq), 9999999LL))
                            : 0u;
                        if (td.blit_us == 0u && t0_qpc > 0 && now_qpc > static_cast<uint64_t>(t0_qpc)) {
                            td.blit_us = static_cast<uint32_t>(std::min<uint64_t>((((now_qpc - static_cast<uint64_t>(t0_qpc)) * 1000000ULL) / static_cast<uint64_t>(s_freq)), 999999ULL));
                        }
                        const uint64_t cur_near = g_vp_nearest_live_calls.load(std::memory_order_relaxed);
                        const uint64_t prev_near = g_td_prev_near_tiles.exchange(cur_near, std::memory_order_relaxed);
                        td.near_tiles = (cur_near >= prev_near)
                            ? static_cast<uint16_t>(std::min<uint64_t>(cur_near - prev_near, 65535ULL)) : 0u;
                        g_topdown_tracer.record_frame(td, td_has_probe ? &tl_td_probe : nullptr, static_cast<uint64_t>(s_freq));
                        g_slow_pin_rec.finish_frame(td, now_qpc);
                        if (area_px >= 1500000LL && live_at_start && !g_autobench.is_busy()) {
                            g_wmpaint_sampler.maybe_launch_once(GetCurrentThreadId(), g_exe_base, g_topdown_tracer.total_frames());
                        }
                    }
                    if (live_at_start && g_stats.playback_active_timers.load(std::memory_order_relaxed) == 0) {
                        if (area_px >= 1500000LL) {
                            const uint64_t fprev = g_full_prev_end_qpc.exchange(now_qpc, std::memory_order_relaxed);
                            if (fprev > 0 && now_qpc > fprev) {
                                const int64_t fgap_us = (static_cast<int64_t>(now_qpc - fprev) * 1000000LL) / s_freq;
                                if (fgap_us > 0 && fgap_us <= 150000LL) {
                                    const uint32_t fslot = g_full_gap_ring_wr.fetch_add(1, std::memory_order_relaxed) & (kNonPbRingSize - 1u);
                                    g_full_gap_ring[fslot].store(static_cast<uint32_t>(fgap_us), std::memory_order_relaxed);
                                }
                            }
                        } else if (area_px > 0) {
                            const uint64_t mprev = g_med_prev_end_qpc.exchange(now_qpc, std::memory_order_relaxed);
                            if (mprev > 0 && now_qpc > mprev) {
                                const int64_t mgap_us = (static_cast<int64_t>(now_qpc - mprev) * 1000000LL) / s_freq;
                                if (mgap_us > 0 && mgap_us <= 150000LL) {
                                    const uint32_t mslot = g_med_gap_ring_wr.fetch_add(1, std::memory_order_relaxed) & 127u;
                                    g_med_gap_ring[mslot].store(static_cast<uint32_t>(mgap_us), std::memory_order_relaxed);
                                }
                            }
                        }
                    }
                }
                if ((tracked_canvas_hwnd || large_canvas) && t0_qpc > 0 && area_px > 0 &&
                    g_stats.playback_active_timers.load(std::memory_order_relaxed) == 0) {
                    const int ab  = live_at_start ? 1 : 0;
                    const int bkt = (area_px < 262144LL) ? 0 : (area_px < 1500000LL) ? 1 : 2;
                    const int64_t b_us = ((li.QuadPart - t0_qpc) * 1000000LL) / s_freq;
                    if (b_us >= 0 && b_us < 1000000LL) {
                        g_ab_bkt_cnt[ab][bkt].fetch_add(1, std::memory_order_relaxed);
                        g_ab_bkt_blit_us[ab][bkt].fetch_add(static_cast<uint64_t>(b_us), std::memory_order_relaxed);
                        g_ab_bkt_rend_us[ab][bkt].fetch_add(static_cast<uint64_t>(td.render_us), std::memory_order_relaxed);
                    }
                }
                if (large_canvas && t0_qpc > 0) {
                    const int ab = live_at_start ? 1 : 0;
                    const int64_t dur_us = ((li.QuadPart - t0_qpc) * 1000000LL) / s_freq;
                    if (dur_us >= 0 && dur_us < 1000000LL) {
                        g_canvas_blit_count.fetch_add(1, std::memory_order_relaxed);
                        g_canvas_blit_total_us.fetch_add(static_cast<uint64_t>(dur_us), std::memory_order_relaxed);
                        g_ab_blit_count[ab].fetch_add(1, std::memory_order_relaxed);
                        g_ab_blit_total_us[ab].fetch_add(static_cast<uint64_t>(dur_us), std::memory_order_relaxed);
                        if (area_px >= 1500000LL) {
                            g_full_blit_count.fetch_add(1, std::memory_order_relaxed);
                            g_full_blit_us_sum.fetch_add(static_cast<uint64_t>(dur_us), std::memory_order_relaxed);
                        } else {
                            g_med_blit_count.fetch_add(1, std::memory_order_relaxed);
                            g_med_blit_us_sum.fetch_add(static_cast<uint64_t>(dur_us), std::memory_order_relaxed);
                        }
                    }
                    const uint64_t prev_end = g_canvas_blit_prev_end_qpc.exchange(now_qpc, std::memory_order_relaxed);
                    const int32_t  prev_ab  = g_ab_prev_live.exchange(ab, std::memory_order_relaxed);
                    const uint64_t ab_prev  = g_ab_prev_end_qpc.exchange(now_qpc, std::memory_order_relaxed);
                    if (prev_end > 0 && now_qpc > prev_end) {
                        const int64_t gap_us = (static_cast<int64_t>(now_qpc - prev_end) * 1000000LL) / s_freq;
                        // Active animation/pan/zoom/brush window: intervals <= 150ms (> 6.6 FPS)
                        if (gap_us > 0 && gap_us <= 150000LL) {
                            g_canvas_blit_active_intervals.fetch_add(1, std::memory_order_relaxed);
                            g_canvas_blit_interval_us_sum.fetch_add(static_cast<uint64_t>(gap_us), std::memory_order_relaxed);
                            if (g_stats.playback_active_timers.load(std::memory_order_relaxed) == 0) {
                                g_canvas_blit_nonpb_intervals.fetch_add(1, std::memory_order_relaxed);
                                g_canvas_blit_nonpb_us_sum.fetch_add(static_cast<uint64_t>(gap_us), std::memory_order_relaxed);
                                const uint32_t slot = g_nonpb_gap_ring_wr.fetch_add(1, std::memory_order_relaxed) & (kNonPbRingSize - 1u);
                                g_nonpb_gap_ring[slot].store(static_cast<uint32_t>(gap_us), std::memory_order_relaxed);
                                if (gap_us < 9000LL)       g_nonpb_bucket_lt9.fetch_add(1, std::memory_order_relaxed);
                                else if (gap_us < 17000LL) g_nonpb_bucket_9_17.fetch_add(1, std::memory_order_relaxed);
                                else if (gap_us < 35000LL) g_nonpb_bucket_17_35.fetch_add(1, std::memory_order_relaxed);
                                else                       g_nonpb_bucket_35_150.fetch_add(1, std::memory_order_relaxed);
                                if (prev_ab == ab && ab_prev > 0 && now_qpc > ab_prev) {
                                    g_ab_nonpb_intervals[ab].fetch_add(1, std::memory_order_relaxed);
                                    g_ab_nonpb_us_sum[ab].fetch_add(static_cast<uint64_t>(gap_us), std::memory_order_relaxed);
                                }
                            }
                        }
                    }
                    flush_wave_b_stats_log(false);
                }
            }
        }
    } paint_notify{ is_canvas_blit, is_large_canvas_blit, is_tracked_canvas_hwnd, g_live_enabled.load(std::memory_order_relaxed), false, false, blit_t0.QuadPart, blit_area_px, blit_hdc, blit_hwnd, has_blit_rc, blit_rc, td_snap, false };
    struct ScopedGpBlitDone {
        HWND        hwnd;
        const void* off;
        bool        has_rc;
        RECT        rc;
        ~ScopedGpBlitDone() noexcept {
            g_gpu_playback.on_screen_blit_done(tl_gp_expect_settle_blit, hwnd, off, has_rc, rc, g_d3d11_presenter);
        }
    } gp_blit_done{ blit_hwnd, offscreen, has_blit_rc, blit_rc };
    g_inv_coalescer.bump_paint_epoch_for(blit_hwnd);
    const bool live = g_live_enabled.load(std::memory_order_relaxed);

    // Engine 82 (GPU Playback Renderer): Canvas-scoped DirectComposition presentation when full-window
    // Engine 72 (`exp_viewport_d3d11_flip`) is OFF! Keeps Timeline, palettes, and rulers on native GDI
    // with 0 ms brush latency overhead when idle, while streaming 8K GPU playback frames directly on GPU.
    if (tl_gpu_vp.active && tl_gpu_vp.is_playback_lease &&
        GetCurrentThreadId() == g_canvas_blit_tid.load(std::memory_order_relaxed)) {
        const uint64_t now_blit_ms = GetTickCount64();
        const uint64_t vp_age_ms = (tl_gpu_vp_stamp_ms != 0ULL && now_blit_ms >= tl_gpu_vp_stamp_ms)
            ? (now_blit_ms - tl_gpu_vp_stamp_ms) : 9999ULL;
        if (vp_age_ms > 200ULL) {
            // Expire any unconsumed PlaybackLease paint so it can never fire later on an unrelated blit!
            tl_gpu_vp.active = false;
            tl_gpu_vp.is_playback_lease = false;
            g_d3d11_presenter.begin_gpu_vp_overlay_capture();
        } else if (blit_hwnd) {
            RECT blit_cli{};
            const bool got_cli = GetClientRect(blit_hwnd, &blit_cli) != FALSE;
            const D3D11FlipRect scope_rc = g_gpu_playback.last_scope_rect();
            if (can_present_e82_playback_lease(
                    live, tl_gpu_vp.active, tl_gpu_vp.is_playback_lease,
                    is_primary_frame_hwnd, is_tracked_canvas_hwnd,
                    offscreen, tl_gpu_vp.window_off, scope_rc,
                    got_cli ? blit_cli.right : 0,
                    got_cli ? blit_cli.bottom : 0,
                    vp_age_ms)) {
                g_last_window_backing_off.store(offscreen, std::memory_order_release);
                D3D11FlipTimings gp_tm{};
                const bool gp_pres = g_d3d11_presenter.try_present_playback_lease(blit_hwnd, scope_rc, tl_gpu_vp, &gp_tm);
                tl_gpu_vp.active = false;
                tl_gpu_vp.is_playback_lease = false;
                if (gp_pres) {
                    g_blit_screen_epoch.fetch_add(1, std::memory_order_release);
                    paint_notify.td.path       = 4u;
                    paint_notify.td.copy_us    = static_cast<uint32_t>(std::min<uint64_t>(gp_tm.copy_us, 999999ULL));
                    paint_notify.td.pres_us    = static_cast<uint32_t>(std::min<uint64_t>(gp_tm.present_us, 999999ULL));
                    paint_notify.td.dxgi_hr    = gp_tm.dxgi_hr;
                    paint_notify.td.dxgi_p_cnt = gp_tm.dxgi_p_cnt;
                    paint_notify.td.dxgi_p_ref = gp_tm.dxgi_p_ref;
                    paint_notify.td.dxgi_s_ref = gp_tm.dxgi_s_ref;
                    paint_notify.td.dxgi_sync_q = gp_tm.dxgi_sqpc;
                    if (gp_tm.dxgi_sqpc > 0ULL) {
                        g_pacer_last_vblank_qpc.store(gp_tm.dxgi_sqpc, std::memory_order_relaxed);
                    }
                    if (g_stats.playback_active_timers.load(std::memory_order_relaxed) == 0) {
                        const uint64_t uq = rb_qpc_now();
                        const uint64_t up = g_exact_pan_prev_qpc.exchange(uq, std::memory_order_relaxed);
                        if (up > 0 && uq > up) {
                            const uint64_t ugap = rb_qpc_to_us(uq - up);
                            if (ugap > 0 && ugap <= 150000ULL) {
                                const uint32_t uslot = g_exact_pan_ring_wr.fetch_add(1, std::memory_order_relaxed) & 127u;
                                g_exact_pan_ring[uslot].store(static_cast<uint32_t>(ugap), std::memory_order_relaxed);
                            }
                        }
                    }
                    if (gp_tm.present_us >= 10000ULL &&
                        g_pacer_cached_mon_hz.load(std::memory_order_relaxed) >= 100u &&
                        !g_e82_ext_limiter_warned.load(std::memory_order_relaxed)) {
                        if (const char* lim = detect_external_frame_limiter_module()) {
                            if (!g_e82_ext_limiter_warned.exchange(true, std::memory_order_acq_rel)) {
                                FILE* df = nullptr;
                                if (_wfopen_s(&df, paths::diag_log_path(), L"a") == 0 && df) {
                                    std::fprintf(df, "[E82-PACE] External frame limiter detected in process: %s (monitor=%uHz, present=%.2fms)\n",
                                        lim,
                                        g_pacer_cached_mon_hz.load(std::memory_order_relaxed),
                                        static_cast<double>(gp_tm.present_us) / 1000.0);
                                    std::fclose(df);
                                }
                            }
                        }
                    }
                    const bool wholly_inside_scope =
                        has_blit_rc &&
                        blit_rc.left   >= scope_rc.x0 && blit_rc.top    >= scope_rc.y0 &&
                        blit_rc.right  <= scope_rc.x1 && blit_rc.bottom <= scope_rc.y1;
                    if (wholly_inside_scope) {
                        paint_notify.skip_gdi_overlays = true;
                        return;
                    }
                    // Bug G: If blit_rc surrounds scope_rc (rulers/timeline outside the DComp canvas visual),
                    // blit ONLY the GDI-owned remainder instead of copying 2.5 MPix behind DComp!
                    // Engine 83 PR 1 (I5 / P1-7): CompositionHost::plan_gdi_blit is the single source of truth. Only
                    // the Canvas layer that presented THIS paint subtracts its claim (== scope_rc); for one hole the
                    // plan is exactly compute_d3d11_perimeter_strips (same rects, same order, golden test T1-2).
                    if (has_blit_rc && src_pt && dc_wrapper && offscreen && std::fabs(scale - 1.0) < 1e-6 &&
                        blit_rc.right > blit_rc.left && blit_rc.bottom > blit_rc.top) {
                        const RectSet8 plan = g_composition_host.plan_gdi_blit(
                            blit_hwnd, blit_rc, composition_layer_bit(CompositionLayer::Canvas) | e83_layer_bits, scale);
                        const bool canvas_hole_hit = !(plan.n == 1u && comp_rect_equal(plan.r[0], blit_rc));
                        if (canvas_hole_hit) {
                            ScopedDockedPanelClip panel_clip(dc_wrapper, dst_pt, size_wh, g_stats, g_cfg.enable_stats);
                            for (uint8_t si = 0; si < plan.n; ++si) {
                                const RECT& st_r = plan.r[si];
                                if (comp_rect_empty(st_r)) continue;
                                int32_t s_dst[2] = { st_r.left, st_r.top };
                                int32_t s_src[2] = { src_pt[0] + (st_r.left - dst_pt[0]), src_pt[1] + (st_r.top - dst_pt[1]) };
                                int32_t s_wh[2]  = { st_r.right - st_r.left, st_r.bottom - st_r.top };
                                g_orig_screen_blit(dc_wrapper, s_dst, offscreen, s_src, s_wh, scale);
                            }
                            paint_notify.skip_canvas_overlays = true;
                            return;
                        }
                    }
                    // Fallback (e.g. non-1.0 scale): let GDI update rulers/timeline cleanly behind the visual.
                }
            } else if (is_primary_frame_hwnd && offscreen && offscreen == tl_gpu_vp.window_off) {
                // Issue #111 P1-2: clear unconsumed PlaybackLease flag on matching primary blit even if gate refused.
                tl_gpu_vp.active = false;
                tl_gpu_vp.is_playback_lease = false;
                g_d3d11_presenter.begin_gpu_vp_overlay_capture();
            }
        }
    }

    // Engine 83 PR 2 (I5 / P1-7): the Timeline layer shows the frame for THIS paint -> GDI blits only the remainder
    // outside its claims (ScopedDockedPanelClip and the HDC overlays are preserved). Never at scale != 1.0.
    if (e83_presented && has_blit_rc && src_pt && dc_wrapper && offscreen && size_wh && std::fabs(scale - 1.0) < 1e-6) {
        const RectSet8 plan = g_composition_host.plan_gdi_blit(blit_hwnd, blit_rc, e83_layer_bits, scale);
        const bool tl_hole_hit = !(plan.n == 1u && comp_rect_equal(plan.r[0], blit_rc));
        if (tl_hole_hit) {
            ScopedDockedPanelClip panel_clip(dc_wrapper, dst_pt, size_wh, g_stats, g_cfg.enable_stats);
            for (uint8_t si = 0; si < plan.n; ++si) {
                const RECT& st_r = plan.r[si];
                if (comp_rect_empty(st_r)) continue;
                int32_t s_dst[2] = { st_r.left, st_r.top };
                int32_t s_src[2] = { src_pt[0] + (st_r.left - dst_pt[0]), src_pt[1] + (st_r.top - dst_pt[1]) };
                int32_t s_wh[2]  = { st_r.right - st_r.left, st_r.bottom - st_r.top };
                g_orig_screen_blit(dc_wrapper, s_dst, offscreen, s_src, s_wh, scale);
            }
            paint_notify.td.path = 5u;
            return;
        }
    }

    // Engine 72 (v3.7.41, Experimental): DirectComposition + D3D11 Hardware Flip-Model Viewport Presenter
    // Detach cleanly if Turbo or the active attachment owner was disabled; never tear down an active Engine 82 PlaybackLease!
    if (g_d3d11_presenter.is_attached_to(blit_hwnd)) {
        const auto cur_owner = g_d3d11_presenter.attach_owner();
        if (cur_owner == D3D11FlipPresenter::AttachOwner::ViewportFlip &&
            (!live || !g_cfg_ext.exp_viewport_d3d11_flip || !g_cfg.accel_screen_blit_mt)) {
            g_d3d11_presenter.detach(D3D11FlipPresenter::AttachOwner::ViewportFlip, true);
        } else if (cur_owner == D3D11FlipPresenter::AttachOwner::PlaybackLease &&
            (!live || !g_cfg_ext.exp_gpu_playback)) {
            g_d3d11_presenter.detach(D3D11FlipPresenter::AttachOwner::PlaybackLease, true);
            g_blit_screen_epoch.fetch_add(1, std::memory_order_release);
        }
    }
    if (live && g_cfg_ext.exp_viewport_d3d11_flip && g_cfg.accel_screen_blit_mt &&
        dc_wrapper && dst_pt && offscreen && src_pt && size_wh && blit_hwnd &&
        (is_large_canvas_blit || is_tracked_canvas_hwnd || g_d3d11_presenter.is_attached_to(blit_hwnd)) &&
        GetCurrentThreadId() == g_canvas_blit_tid.load(std::memory_order_relaxed)) {
        if (is_tracked_canvas_hwnd || is_large_canvas_blit) {
            g_last_window_backing_off.store(offscreen, std::memory_order_release);
        }
        if (tl_in_gpu_vp_cpu_frame) {
            g_gpu_vp_prev_unsupported.store(tl_gpu_vp_unsupported_seen, std::memory_order_release);
            tl_in_gpu_vp_cpu_frame = false;
            tl_gpu_vp_unsupported_seen = false;
        }
        const uint32_t phys = detect_physical_core_count();
        const uint32_t interactive_cap = (phys > 2u) ? (phys - 1u) : phys;
        uint32_t blit_threads = g_cfg.parallel_for_threads;
        if (blit_threads > interactive_cap) blit_threads = interactive_cap;
        const bool active_stroke = g_cfg_ext.exp_brush_draw_turbo &&
            timeline_3d_state().is_active_brush_stroke(1500ULL);
        const bool ovr_live = g_live_enabled.load(std::memory_order_relaxed) && g_cfg.enabled;
        const bool sf_ovr_now = ovr_live && g_smart_fill.needs_overlay();
        const bool hud_now =
            sf_ovr_now ||
            g_playback_scrub.is_hud_visible(blit_hwnd, g_cfg, g_cfg_ext) ||
            (ovr_live && g_redo_recovery.is_hud_visible(blit_hwnd, g_cfg_ext));
        const bool bsl_on = ovr_live && g_cfg_ext.exp_brush_size_lock;
        const bool vp_on  = ovr_live && g_cfg_ext.exp_vertical_panel_dock;
        const bool tl_ovr = g_temp_loop.needs_overlay_in_rect(blit_hwnd, has_blit_rc ? &blit_rc : nullptr, g_cfg, g_cfg_ext)
                         || g_cmdbar_groups.needs_overlay_in_rect(blit_hwnd, has_blit_rc ? &blit_rc : nullptr, current_cmdbar_groups_cfg())
                         || g_brush_size_lock.needs_overlay_in_rect(blit_hwnd, has_blit_rc ? &blit_rc : nullptr, bsl_on)
                         || g_vertical_panel_dock.needs_overlay_in_rect(blit_hwnd, has_blit_rc ? &blit_rc : nullptr, vp_on);
        auto draw_gdi_cb = [](HDC surf_dc, HWND hw, const RECT& drc, void* /*ctx*/) {
            const bool live_cb = g_live_enabled.load(std::memory_order_relaxed) && g_cfg.enabled;
            if (live_cb) g_smart_fill.draw_overlay(surf_dc, hw);
            g_playback_scrub.draw_hud_pill(surf_dc, hw, g_cfg, g_cfg_ext);
            if (live_cb) g_redo_recovery.draw_hud_pill(surf_dc, hw, g_cfg_ext);
            g_temp_loop.draw_ruler_overlay(surf_dc, hw, &drc, g_cfg, g_cfg_ext);
            g_cmdbar_groups.draw_overlay(surf_dc, hw, &drc, current_cmdbar_groups_cfg());
            g_brush_size_lock.draw_overlay(surf_dc, hw, &drc, live_cb && g_cfg_ext.exp_brush_size_lock);
            g_vertical_panel_dock.draw_divider_overlay(surf_dc, hw, &drc, live_cb && g_cfg_ext.exp_vertical_panel_dock);
        };
        D3D11FlipTimings f_tm{};
        tl_td_probe.active = false;
        if (tl_gpu_vp.active) {
            tl_gpu_vp.skip_unchanged_strips = !tl_gpu_vp_ruler_rebuilt;
        }
        tl_gpu_vp_ruler_rebuilt = false;
        const GpuViewportFrameParams* gpu_vp_ptr = (tl_gpu_vp.active && tl_gpu_vp.window_off == offscreen) ? &tl_gpu_vp : nullptr;
        D3D11FlipRect stale_protect_rc{};
        const D3D11FlipRect* stale_protect_ptr = nullptr;
        if (!gpu_vp_ptr && !tl_gpu_vp_cpu_painted_main &&
            g_gpu_vp_window_off_stale.load(std::memory_order_acquire) &&
            offscreen == g_gpu_vp_stale_win_off &&
            g_gpu_vp_stale_clip_rc.right > g_gpu_vp_stale_clip_rc.left &&
            g_gpu_vp_stale_clip_rc.bottom > g_gpu_vp_stale_clip_rc.top) {
            stale_protect_rc = D3D11FlipRect{
                g_gpu_vp_stale_clip_rc.left, g_gpu_vp_stale_clip_rc.top,
                g_gpu_vp_stale_clip_rc.right, g_gpu_vp_stale_clip_rc.bottom
            };
            stale_protect_ptr = &stale_protect_rc;
        }
        tl_gpu_vp_cpu_painted_main = false;
        ViewportPixelProbe* probe_ptr = (!gpu_vp_ptr && !stale_protect_ptr && blit_area_px >= 500000LL) ? &tl_td_probe : nullptr;
        const bool presented = g_d3d11_presenter.try_present(
                dc_wrapper, dst_pt, offscreen, src_pt, size_wh, scale,
                g_fast_canvas_pool, blit_threads, active_stroke,
                hud_now, tl_ovr, draw_gdi_cb, nullptr, &f_tm, probe_ptr, gpu_vp_ptr, stale_protect_ptr, sf_ovr_now);
        if (presented && f_tm.full_sync) {
            g_gpu_vp_window_off_stale.store(false, std::memory_order_release);
        }
        const bool was_gpu_vp = (gpu_vp_ptr != nullptr);
        uint64_t gpu_vp_mat_hash = 0ULL;
        if (was_gpu_vp) {
            uint64_t h = 14695981039346656037ULL;
            const auto* mb = reinterpret_cast<const uint8_t*>(gpu_vp_ptr->matrix6);
            for (size_t k = 0; k < sizeof(gpu_vp_ptr->matrix6); ++k) { h ^= mb[k]; h *= 1099511628211ULL; }
            h ^= static_cast<uint64_t>(static_cast<uint32_t>(gpu_vp_ptr->origin_x)); h *= 1099511628211ULL;
            h ^= static_cast<uint64_t>(static_cast<uint32_t>(gpu_vp_ptr->origin_y)); h *= 1099511628211ULL;
            h ^= gpu_vp_ptr->content_gen; h *= 1099511628211ULL;
            gpu_vp_mat_hash = h;
        }
        tl_gpu_vp.active = false;
        if (presented) {
            paint_notify.skip_gdi_overlays = true;
            paint_notify.td.path       = was_gpu_vp ? 3u : 2u;
            paint_notify.td.full_sync  = f_tm.full_sync ? 1u : 0u;
            paint_notify.td.copy_us    = static_cast<uint32_t>(std::min<uint64_t>(f_tm.copy_us, 999999ULL));
            paint_notify.td.pres_us    = static_cast<uint32_t>(std::min<uint64_t>(f_tm.present_us, 999999ULL));
            paint_notify.td.dxgi_hr    = f_tm.dxgi_hr;
            paint_notify.td.dxgi_p_cnt = f_tm.dxgi_p_cnt;
            paint_notify.td.dxgi_p_ref = f_tm.dxgi_p_ref;
            paint_notify.td.dxgi_s_ref = f_tm.dxgi_s_ref;
            paint_notify.td.dxgi_sync_q = f_tm.dxgi_sqpc;
            if (f_tm.dxgi_sqpc > 0ULL) {
                g_pacer_last_vblank_qpc.store(f_tm.dxgi_sqpc, std::memory_order_relaxed);
            }
            if (was_gpu_vp) {
                tl_td_probe.active = true;
                std::memset(tl_td_probe.grid_hit, 1, sizeof(tl_td_probe.grid_hit));
                std::memset(tl_td_probe.strip_hit, 0, sizeof(tl_td_probe.strip_hit));
                std::memset(tl_td_probe.chrome_hit, 0, sizeof(tl_td_probe.chrome_hit));
                const uint32_t lo = static_cast<uint32_t>(gpu_vp_mat_hash & 0x00FFFFFFu);
                const uint32_t hi = static_cast<uint32_t>((gpu_vp_mat_hash >> 24) & 0x00FFFFFFu);
                for (int i = 0; i < ViewportPixelProbe::kGridTotal; ++i) {
                    tl_td_probe.grid_px[i] = (lo ^ (hi + static_cast<uint32_t>(i) * 2654435761u)) & 0x00FFFFFFu;
                }
                probe_ptr = &tl_td_probe;
            }
            paint_notify.td_has_probe  = (probe_ptr != nullptr && probe_ptr->active);
            g_e72_prep_us.fetch_add(f_tm.prep_us, std::memory_order_relaxed);
            g_e72_copy_us.fetch_add(f_tm.copy_us, std::memory_order_relaxed);
            g_e72_present_us.fetch_add(f_tm.present_us, std::memory_order_relaxed);
            if (blit_area_px >= 1500000LL) {
                g_e72_large_hits.fetch_add(1, std::memory_order_relaxed);
                g_e72_large_copy_us.fetch_add(f_tm.copy_us, std::memory_order_relaxed);
                g_e72_large_pres_us.fetch_add(f_tm.present_us, std::memory_order_relaxed);
                if (g_stats.playback_active_timers.load(std::memory_order_relaxed) == 0) {
                    const uint64_t uq = rb_qpc_now();
                    const uint64_t up = g_exact_pan_prev_qpc.exchange(uq, std::memory_order_relaxed);
                    if (up > 0 && uq > up) {
                        const uint64_t ugap = rb_qpc_to_us(uq - up);
                        if (ugap > 0 && ugap <= 150000ULL) {
                            const uint32_t uslot = g_exact_pan_ring_wr.fetch_add(1, std::memory_order_relaxed) & 127u;
                            g_exact_pan_ring[uslot].store(static_cast<uint32_t>(ugap), std::memory_order_relaxed);
                        }
                    }
                }
            } else {
                g_e72_small_hits.fetch_add(1, std::memory_order_relaxed);
            }
            return;
        }
    }
    ScopedDockedPanelClip panel_clip(dc_wrapper, dst_pt, size_wh, g_stats, g_cfg.enable_stats);
    auto& st = ScreenBlitBatcher::tls();
    const bool playback_now = (g_stats.playback_active_timers.load(std::memory_order_relaxed) > 0);
    // v3.7.27: Only query GetAsyncKeyState(VK_SPACE / VK_MBUTTON) when playback VSync could actually fire!
    // Eliminates 2 win32k syscalls on EVERY non-playback canvas draw / pan / zoom blit!
    bool vsync_active = false;
    if (live && g_cfg.playback_vsync && playback_now) {
        const bool scrub_dragging = g_playback_scrub.is_dragging();
        const bool pan_or_drag_active =
            timeline_3d_state().lmb_down_hint.load(std::memory_order_relaxed) ||
            ((GetAsyncKeyState(VK_SPACE)   & 0x8000) != 0) ||
            ((GetAsyncKeyState(VK_MBUTTON) & 0x8000) != 0);
        vsync_active = !scrub_dragging && !pan_or_drag_active;
    }
    // v3.7.28: Direct 1x L3-hot StretchDIBits for all non-VSync blits!
    // Live Gen #26 A/B profiling proved ScreenBlitMtEngine + BitBlt staging double-copy took
    // 96 UI samples (20.3% of UI thread, 0.00 MPx clip saved) vs stock StretchDIBits's 3-10 samples!
    // Windows DWM already double-buffers BeginPaint..EndPaint atomically; keep ScreenBlitMtEngine
    // + ScreenBlitBatcher strictly for tear-free active playback VSync (vsync_active == true)!
    if (vsync_active && g_cfg.accel_screen_blit_batch &&
        !st.active && dc_wrapper && dst_pt && size_wh && g_orig_StretchDIBits) {
        HDC hdc = blit_hdc;
        const int32_t w = size_wh[0];
        const int32_t h = size_wh[1];
        // Engine 17v5: 8-Core Direct Parallel ScreenBlitOffscreenToHDC for tear-free playback VSync
        if (g_cfg.accel_screen_blit_mt && offscreen && src_pt) {
            st.vsync_playback    = true;
            st.vsync_min_px      = g_cfg.playback_vsync_min_px;
            st.vsync_coalesce_ms = g_cfg.playback_vsync_coalesce_ms;
            st.vsync_guard_ms    = g_cfg.playback_vsync_guard_ms;
            const bool did_mt = g_screen_blit_mt.try_blit_mt(
                dc_wrapper, dst_pt, offscreen, src_pt, size_wh,
                st, g_fast_canvas_pool, g_cfg.parallel_for_threads,
                g_stats, g_cfg.enable_stats, false
            );
            st.vsync_playback = false;
            if (did_mt) return;
        }
        if (hdc && w > 0 && h > 0 && st.ensure(hdc, w, h)) {
            st.active            = true;
            st.vsync_playback    = true;
            st.vsync_min_px      = g_cfg.playback_vsync_min_px;
            st.vsync_coalesce_ms = g_cfg.playback_vsync_coalesce_ms;
            st.vsync_guard_ms    = g_cfg.playback_vsync_guard_ms;
            st.target_hdc        = hdc;
            st.origin_x          = dst_pt[0];
            st.origin_y          = dst_pt[1];
            st.stage_w           = w;
            st.stage_h           = h;
            st.reset_tiles();

            g_orig_screen_blit(dc_wrapper, dst_pt, offscreen, src_pt, size_wh, scale);

            if (st.tile_count > 0) {
                st.flush(g_stats, g_cfg.enable_stats);
            }
            st.active         = false;
            st.vsync_playback = false;
            st.target_hdc     = nullptr;
            return;
        }
    }
    // Engine 71v3 (v3.7.40, Experimental): Full-Viewport Fast Single-Present + Adaptive Motion Fast-Copy + Exact Tile-Diff!
    // Keeps small/medium brush blits (< 1.0 MPx, already 0.17 ms) on stock direct StretchDIBits,
    // while replacing ~30-66 per-tile GDI StretchDIBits kernel calls on large viewport frames (>= 1.0 MPx,
    // 1:1 scale) with 7-core write-only AVX2 gather during active pan/zoom + exact tile-diff zero-skip/partial-span otherwise!
    const bool e71_active_stroke = timeline_3d_state().is_active_brush_stroke(400ULL);
    if (!vsync_active && live && g_cfg_ext.exp_viewport_fast_blit && g_cfg.accel_screen_blit_mt &&
        !st.active && dc_wrapper && dst_pt && offscreen && src_pt && size_wh &&
        blit_area_px >= (e71_active_stroke ? 1500000LL : 1048576LL)) {
        if (scale > 0.999999 && scale < 1.000001) {
            const uint32_t phys = detect_physical_core_count();
            const uint32_t interactive_cap = (phys > 2u) ? (phys - 1u) : phys;
            uint32_t blit_threads = g_cfg.parallel_for_threads;
            if (blit_threads > interactive_cap) blit_threads = interactive_cap;
            st.vsync_playback = false;
            const uint64_t cur_epoch = g_blit_screen_epoch.load(std::memory_order_acquire);
            const bool e71_ovr_live = live && g_cfg.enabled;
            const bool want_sf_pre_overlay =
                e71_ovr_live && (is_large_canvas_blit || is_tracked_canvas_hwnd) && g_smart_fill.needs_overlay();
            const bool allow_diff = !g_playback_scrub.is_dragging() && !want_sf_pre_overlay;
            auto e71_pre_overlay_cb = [](HDC mem_dc, HWND hw, int32_t, int32_t, int32_t, int32_t, void*) {
                const bool live_cb = g_live_enabled.load(std::memory_order_relaxed) && g_cfg.enabled;
                if (live_cb) g_smart_fill.draw_overlay(mem_dc, hw);
                g_playback_scrub.draw_hud_pill(mem_dc, hw, g_cfg, g_cfg_ext);
                if (live_cb) g_redo_recovery.draw_hud_pill(mem_dc, hw, g_cfg_ext);
            };
            ScreenBlitMtTimings tm{};
            const bool did_mt = g_screen_blit_mt.try_blit_mt(
                dc_wrapper, dst_pt, offscreen, src_pt, size_wh,
                st, g_fast_canvas_pool, blit_threads,
                g_stats, g_cfg.enable_stats, e71_active_stroke, &tm,
                allow_diff, cur_epoch, csp_dirty_covers_blit,
                want_sf_pre_overlay ? static_cast<ScreenBlitMtEngine::PreBitBltOverlayFn>(e71_pre_overlay_cb) : nullptr,
                nullptr
            );
            if (did_mt) {
                if (want_sf_pre_overlay) {
                    paint_notify.skip_canvas_overlays = true;
                }
                paint_notify.td.path    = 1u;
                paint_notify.td.copy_us = static_cast<uint32_t>(std::min<uint64_t>(tm.copy_us, 999999ULL));
                paint_notify.td.pres_us = static_cast<uint32_t>(std::min<uint64_t>(tm.bitblt_us, 999999ULL));
                g_e71_hits.fetch_add(1, std::memory_order_relaxed);
                g_e71_prep_us.fetch_add(tm.prep_us, std::memory_order_relaxed);
                g_e71_copy_us.fetch_add(tm.copy_us, std::memory_order_relaxed);
                g_e71_bitblt_us.fetch_add(tm.bitblt_us, std::memory_order_relaxed);
                g_e71_changed_tiles_sum.fetch_add(tm.changed_tiles, std::memory_order_relaxed);
                g_e71_total_tiles_sum.fetch_add(tm.total_tiles, std::memory_order_relaxed);
                g_e71_blt_calls_sum.fetch_add(tm.blt_calls, std::memory_order_relaxed);
                if (tm.present_mode == 0)      g_e71_zero_skip.fetch_add(1, std::memory_order_relaxed);
                else if (tm.present_mode == 1) g_e71_partial_span.fetch_add(1, std::memory_order_relaxed);
                else if (tm.present_mode == 2) g_e71_bbox_blt.fetch_add(1, std::memory_order_relaxed);
                else                           g_e71_full_blt.fetch_add(1, std::memory_order_relaxed);
                if (tm.bypass_reason == 1)      g_e71_bypass_epoch.fetch_add(1, std::memory_order_relaxed);
                else if (tm.bypass_reason == 2) g_e71_bypass_dirty.fetch_add(1, std::memory_order_relaxed);
                else if (tm.bypass_reason == 3) g_e71_bypass_clip.fetch_add(1, std::memory_order_relaxed);
                else if (tm.bypass_reason == 4) g_e71_bypass_timeout.fetch_add(1, std::memory_order_relaxed);
                else if (tm.bypass_reason == 5) g_e71_bypass_fg.fetch_add(1, std::memory_order_relaxed);
                else if (tm.bypass_reason == 6) g_e71_bypass_motion.fetch_add(1, std::memory_order_relaxed);

                const uint64_t uq = rb_qpc_now();
                auto push_ring128 = [&](std::atomic<uint64_t>& prev_q, std::atomic<uint32_t>* ring, std::atomic<uint32_t>& wr) {
                    const uint64_t up = prev_q.exchange(uq, std::memory_order_relaxed);
                    if (up > 0 && uq > up) {
                        const uint64_t ugap = rb_qpc_to_us(uq - up);
                        if (ugap > 0 && ugap <= 150000ULL) {
                            const uint32_t uslot = wr.fetch_add(1, std::memory_order_relaxed) & 127u;
                            ring[uslot].store(static_cast<uint32_t>(ugap), std::memory_order_relaxed);
                        }
                    }
                };
                if (tm.changed_tiles > 0 && g_stats.playback_active_timers.load(std::memory_order_relaxed) == 0) {
                    push_ring128(g_exact_uniq_prev_qpc, g_exact_uniq_ring, g_exact_uniq_ring_wr);
                    if (tm.changed_tiles * 4u >= tm.total_tiles) {
                        push_ring128(g_exact_pan_prev_qpc, g_exact_pan_ring, g_exact_pan_ring_wr);
                    } else {
                        push_ring128(g_exact_part_prev_qpc, g_exact_part_ring, g_exact_part_ring_wr);
                    }
                }
                const uint64_t prev_h = g_e71_prev_hash.exchange(tm.content_hash, std::memory_order_relaxed);
                if (tm.content_hash != prev_h) {
                    g_e71_unique_frames.fetch_add(1, std::memory_order_relaxed);
                    push_ring128(g_e71_unique_prev_qpc, g_unique_full_ring, g_unique_full_ring_wr);
                } else {
                    g_e71_dup_frames.fetch_add(1, std::memory_order_relaxed);
                }
                return;
            }
            g_e71_aborts.fetch_add(1, std::memory_order_relaxed);
        } else {
            g_e71_skip_scale.fetch_add(1, std::memory_order_relaxed);
            g_e71_last_scale_milli.store(static_cast<int32_t>(scale * 1000.0 + 0.5), std::memory_order_relaxed);
        }
    }
    // Any non-E71 blit to the tracked canvas HWND modifies screen pixels without updating st.bits -> bump screen epoch!
    if (is_tracked_canvas_hwnd || is_large_canvas_blit) {
        g_blit_screen_epoch.fetch_add(1, std::memory_order_release);
    }
    if (live && !vsync_active && g_cfg.enable_stats) {
        g_stats.screen_blit_direct_skips.fetch_add(1, std::memory_order_relaxed);
    }
    if (vsync_active && size_wh && size_wh[0] > 0 && size_wh[1] > 0) {
        st.vsync_playback    = true;
        st.vsync_min_px      = g_cfg.playback_vsync_min_px;
        st.vsync_coalesce_ms = g_cfg.playback_vsync_coalesce_ms;
        st.vsync_guard_ms    = g_cfg.playback_vsync_guard_ms;
        const int64_t area = static_cast<int64_t>(size_wh[0]) * static_cast<int64_t>(size_wh[1]);
        const bool did = st.maybe_dwm_vsync(area, g_stats, g_cfg.enable_stats);
        st.vsync_playback = false;
        g_orig_screen_blit(dc_wrapper, dst_pt, offscreen, src_pt, size_wh, scale);
        if (did) GdiFlush();
        return;
    }
    g_orig_screen_blit(dc_wrapper, dst_pt, offscreen, src_pt, size_wh, scale);
}

// ============================================================================
// ENGINE 19 + ENGINE 75 + ENGINE 69v3 DETOUR: InvalidateRectInner (0x141B6F5A5)
// ============================================================================
static inline void flush_vblank_deferred_to_hwnd(HWND ch, bool is_vblank_flush) noexcept {
    RECT rc{};
    if (ch && g_vblank_dirty_pacer.take_pending(rc, is_vblank_flush)) {
        ::InvalidateRect(ch, &rc, FALSE);
        g_pacer_dirty_pending.store(true, std::memory_order_release);
    }
}

static inline void flush_ruler_ticks_to_hwnd(HWND ch, bool force_flush) noexcept {
    if (!ch) return;
    static thread_local bool tl_flushing_ruler = false;
    if (tl_flushing_ruler) return;
    // v3.7.51 FIX: Never let Windows union top_rc + left_rc (or a hairline + canvas brush dab)
    // into a giant 1600x800 BeginPaint rcPaint! Flush pending canvas first on force_flush,
    // then repaint top_rc and left_rc as TWO separate synchronous tiny-strip RedrawWindow calls!
    if (::GetUpdateRect(ch, nullptr, FALSE)) {
        if (!force_flush) return;
        tl_flushing_ruler = true;
        g_pacer_wmpaint_entry_qpc.store(rb_qpc_now(), std::memory_order_relaxed);
        ::UpdateWindow(ch);
        tl_flushing_ruler = false;
    }
    RECT top_rc{}, left_rc{};
    bool got_top = false, got_left = false;
    if (g_ruler_tick_guard.take_pending(top_rc, got_top, left_rc, got_left)) {
        tl_flushing_ruler = true;
        if (got_top) {
            g_pacer_wmpaint_entry_qpc.store(rb_qpc_now(), std::memory_order_relaxed);
            ::RedrawWindow(ch, &top_rc, nullptr, RDW_INVALIDATE | RDW_UPDATENOW | RDW_NOERASE);
        }
        if (got_left) {
            g_pacer_wmpaint_entry_qpc.store(rb_qpc_now(), std::memory_order_relaxed);
            ::RedrawWindow(ch, &left_rc, nullptr, RDW_INVALIDATE | RDW_UPDATENOW | RDW_NOERASE);
        }
        tl_flushing_ruler = false;
    }
}

static inline void flush_chrome_strip_to_hwnd(HWND ch, bool force_flush) noexcept {
    if (!ch) return;
    static thread_local bool tl_flushing_chrome = false;
    if (tl_flushing_chrome) return;
    if (::GetUpdateRect(ch, nullptr, FALSE)) {
        if (!force_flush) return;
        tl_flushing_chrome = true;
        g_pacer_wmpaint_entry_qpc.store(rb_qpc_now(), std::memory_order_relaxed);
        ::UpdateWindow(ch);
        tl_flushing_chrome = false;
    }
    RECT rc{};
    if (g_chrome_strip_guard.take_pending(rc)) {
        tl_flushing_chrome = true;
        g_pacer_wmpaint_entry_qpc.store(rb_qpc_now(), std::memory_order_relaxed);
        ::RedrawWindow(ch, &rc, nullptr, RDW_INVALIDATE | RDW_UPDATENOW | RDW_NOERASE);
        tl_flushing_chrome = false;
    }
}

static inline void flush_timeline_bbox_to_hwnd(HWND ch, bool force_flush) noexcept {
    if (!ch) return;
    static thread_local bool tl_flushing_tl = false;
    if (tl_flushing_tl) return;
    if (::GetUpdateRect(ch, nullptr, FALSE)) {
        if (!force_flush) return;
        tl_flushing_tl = true;
        g_pacer_wmpaint_entry_qpc.store(rb_qpc_now(), std::memory_order_relaxed);
        ::UpdateWindow(ch);
        tl_flushing_tl = false;
    }
    RECT rc{};
    if (g_timeline_bbox_guard.take_pending(rc)) {
        tl_flushing_tl = true;
        g_pacer_wmpaint_entry_qpc.store(rb_qpc_now(), std::memory_order_relaxed);
        ::RedrawWindow(ch, &rc, nullptr, RDW_INVALIDATE | RDW_UPDATENOW | RDW_NOERASE);
        tl_flushing_tl = false;
    }
}

static void __fastcall detour_invalidate_rect_inner(void* pw_win, const int32_t* rect) {
    ScopedRbSubTimer rb_sub(&tl_rf.inv_pt_ticks, &tl_rf.inv_pt_calls);
    const bool live_on = g_live_enabled.load(std::memory_order_relaxed);
    const HWND tracked_canvas_h = reinterpret_cast<HWND>(g_canvas_last_blit_hwnd.load(std::memory_order_relaxed));
    const bool has_valid_rc = (pw_win && rect && rect[0] < rect[2] && rect[1] < rect[3]);
    const HWND inv_hwnd = has_valid_rc
        ? *reinterpret_cast<HWND*>(reinterpret_cast<uint8_t*>(pw_win) + 0xD0)
        : nullptr;
    const bool is_tracked_canvas = (inv_hwnd != nullptr && inv_hwnd == tracked_canvas_h);
    const bool is_ui_thread = (GetCurrentThreadId() == g_canvas_blit_tid.load(std::memory_order_relaxed));

    // v3.7.50: Use zero-syscall UI-thread cached key/button state (refreshed once per message in
    // detour_pretranslate_msg!) instead of 8x NtUserGetKeyState syscalls per InvalidateRectInner
    // (was 5.8% of total UI thread time / 96 kernel transitions per WM_MOUSEMOVE!).
    const bool lmb_dn = is_ui_thread ? tl_ui_lmb_dn   : false;
    const bool mmb_dn = is_ui_thread ? tl_ui_mmb_dn   : false;
    const bool spc_dn = is_ui_thread ? tl_ui_space_dn : false;
    const bool vp_xform_recent = is_ui_thread && (g_cfg_ext.exp_viewport_d3d11_flip != 0) &&
        !timeline_3d_state().is_brush_down_active() &&
        (GetTickCount64() <= g_gpu_vp_xform_active_until_ms.load(std::memory_order_relaxed));
    const bool active_pan_drag = (mmb_dn || (lmb_dn && spc_dn) || g_smooth_viewport.is_animating() || vp_xform_recent);

    // Engine 75v3 (v3.7.50, Experimental): Active-Brush & Fast-Hover Ruler-Tick BBox Bloat Guard
    // Defers 1x14 / 14x1 ruler hairline cursor ticks during active brush strokes AND fast canvas hover
    // so BeginPaint's single rcPaint never blows up from an 18x18 cursor or 78x66 brush dab to a
    // 2123x633 full-canvas rect!
    if (live_on && is_tracked_canvas && is_ui_thread &&
        g_cfg_ext.exp_viewport_120fps_pacer && g_cfg_ext.exp_brush_draw_turbo &&
        (g_stats.playback_active_timers.load(std::memory_order_relaxed) == 0) &&
        !active_pan_drag && !spc_dn && !mmb_dn &&
        !g_playback_scrub.is_dragging() &&
        !timeline_3d_state().lmb_scrub_hold.load(std::memory_order_relaxed)) {
        if (g_ruler_tick_guard.maybe_defer(rect[0], rect[1], rect[2], rect[3], GetTickCount64())) {
            return;
        }
    }

    // Engine 75v2 (v3.7.47, Experimental): Active Pan/Zoom/Rotate Top-Chrome BBox Bloat Guard
    // Defers 0:0:3357x24 title/menu-bar zoom% updates during active Space+LMB / MMB canvas drag
    // so BeginPaint's union rcPaint stays tightly on the canvas instead of repainting the entire Left Dock!
    if (live_on && is_tracked_canvas && is_ui_thread &&
        g_cfg_ext.exp_viewport_120fps_pacer &&
        active_pan_drag &&
        (g_stats.playback_active_timers.load(std::memory_order_relaxed) == 0) &&
        !g_playback_scrub.is_dragging() &&
        !timeline_3d_state().lmb_scrub_hold.load(std::memory_order_relaxed)) {
        if (g_chrome_strip_guard.maybe_defer(rect[0], rect[1], rect[2], rect[3], GetTickCount64())) {
            return;
        }
    }

    // Engine 75v4 (v3.7.52 / v3.8.7, Experimental): Canvas/Timeline BBox-Union Split Guard!
    // Prevents WM_LBUTTONUP (stroke commit) and Ctrl+Z from unioning canvas dirty rects
    // (y ~ 116..1460) with Timeline dirty rects (y ~ 1542..1917) into a 2806x1801 15-40ms freeze.
    // v3.8.7 FIX: NEVER defer during active pan drags (Space+LMB/MMB), NEVER while the cursor is
    // on the Timeline, and NEVER unless an actual NON-Timeline canvas dirty rect (or physical
    // canvas brush stroke) is pending — fixes the 150ms / 6.4 FPS Timeline panning lock!
    if (live_on && is_tracked_canvas && is_ui_thread &&
        g_cfg_ext.exp_viewport_120fps_pacer && g_cfg_ext.exp_brush_draw_turbo &&
        (g_stats.playback_active_timers.load(std::memory_order_relaxed) == 0) &&
        !g_playback_scrub.is_dragging() &&
        !timeline_3d_state().lmb_scrub_hold.load(std::memory_order_relaxed)) {
        RECT tl_lay{};
        if (g_temp_loop.get_layout_rect(tl_lay, inv_hwnd) && tl_lay.top >= 400) {
            const bool cursor_on_tl =
                tl_ui_cursor_valid &&
                g_temp_loop.has_screen_timeline_rect() &&
                g_temp_loop.is_screen_pt_near_timeline(tl_ui_cursor_pt, 16);
            if (TimelinePanelBBoxGuard::should_defer_timeline_rect(
                    active_pan_drag || spc_dn || mmb_dn,
                    cursor_on_tl,
                    g_csp_dirty_valid.load(std::memory_order_relaxed),
                    g_csp_dirty_y0.load(std::memory_order_relaxed),
                    tl_lay,
                    timeline_3d_state().is_brush_down_active()) &&
                g_timeline_bbox_guard.maybe_defer(rect[0], rect[1], rect[2], rect[3], tl_lay, GetTickCount64())) {
                return;
            }
        }
    }

    // Engine 69v3 (v3.7.45 / v3.7.50, Experimental): VBlank Phase-Locked Deferred Dirty Pacer
    // Strictly during active full-viewport canvas pan/zoom/rotate (NOT brush strokes!), defers
    // intra-VBlank ::InvalidateRect calls so 250-1000Hz pan input locks 1:1 to 165Hz FLIP_DISCARD.
    // v3.7.50 FIX: Never VBlank-defer fast brush dabs (<1ms render) so pen-to-ink latency stays <1.5ms!
    bool deferred_for_vblank = false;
    uint64_t inv_qpc_now = 0ULL;
    static const uint64_t s_inv_qpc_freq = []() noexcept {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return (f.QuadPart > 0) ? static_cast<uint64_t>(f.QuadPart) : 10000000ULL;
    }();
    if (live_on && is_tracked_canvas && is_ui_thread &&
        g_cfg_ext.exp_viewport_120fps_pacer &&
        active_pan_drag &&
        (g_stats.playback_active_timers.load(std::memory_order_relaxed) == 0) &&
        !g_playback_scrub.is_dragging() &&
        !timeline_3d_state().lmb_scrub_hold.load(std::memory_order_relaxed) &&
        !tl_rf.active &&
        t_in_composite_or_3d == 0 && t_in_pure_ui_overlay_op == 0) {
        const uint64_t ps_q = g_pacer_last_paint_start_qpc.load(std::memory_order_relaxed);
        if (ps_q > 0ULL) {
            inv_qpc_now = rb_qpc_now();
            if (inv_qpc_now > ps_q) {
                const uint64_t since_start_us = ((inv_qpc_now - ps_q) * 1000000ULL) / s_inv_qpc_freq;
                const uint32_t mon_hz = clamp_monitor_refresh_hz(g_pacer_cached_mon_hz.load(std::memory_order_relaxed));
                const uint64_t period_us = compute_vblank_pacer_period_us(mon_hz);
                if (g_vblank_dirty_pacer.should_defer(since_start_us, period_us)) {
                    g_vblank_dirty_pacer.accumulate(rect[0], rect[1], rect[2], rect[3]);
                    deferred_for_vblank = true;
                }
            }
        }
    }

    if (!deferred_for_vblank) {
        if (is_tracked_canvas && is_ui_thread && g_vblank_dirty_pacer.has_pending()) {
            flush_vblank_deferred_to_hwnd(inv_hwnd, false);
        }
        bool handled = false;
        if (live_on && g_cfg.accel_invalidate_coalesce) {
            handled = g_inv_coalescer.invalidate_fast(
                pw_win, rect, g_cfg.invalidate_burst_thresh, g_cfg.invalidate_window_ms,
                g_stats, g_cfg.enable_stats);
        }
        if (!handled) {
            g_orig_invalidate_rect(pw_win, rect);
        }
    }
    // Engine 69 (v3.7.34/35) & Engine 71v2 (v3.7.38): Flag pending canvas dirty region, record first-dirty QPC,
    // and union CSP-originated client dirty bbox so E71v2 distinguishes internal repaints from external uncovers!
    if (is_tracked_canvas) {
        if (is_ui_thread) {
            if (!g_csp_dirty_valid.load(std::memory_order_relaxed)) {
                g_csp_dirty_x0.store(rect[0], std::memory_order_relaxed);
                g_csp_dirty_y0.store(rect[1], std::memory_order_relaxed);
                g_csp_dirty_x1.store(rect[2], std::memory_order_relaxed);
                g_csp_dirty_y1.store(rect[3], std::memory_order_relaxed);
                g_csp_dirty_valid.store(true, std::memory_order_release);
            } else {
                if (rect[0] < g_csp_dirty_x0.load(std::memory_order_relaxed)) g_csp_dirty_x0.store(rect[0], std::memory_order_relaxed);
                if (rect[1] < g_csp_dirty_y0.load(std::memory_order_relaxed)) g_csp_dirty_y0.store(rect[1], std::memory_order_relaxed);
                if (rect[2] > g_csp_dirty_x1.load(std::memory_order_relaxed)) g_csp_dirty_x1.store(rect[2], std::memory_order_relaxed);
                if (rect[3] > g_csp_dirty_y1.load(std::memory_order_relaxed)) g_csp_dirty_y1.store(rect[3], std::memory_order_relaxed);
            }
        } else {
            g_blit_screen_epoch.fetch_add(1, std::memory_order_release);
        }
        bool is_first_dirty_now = false;
        if (g_pacer_first_dirty_qpc.load(std::memory_order_relaxed) == 0ULL) {
            if (inv_qpc_now == 0ULL) inv_qpc_now = rb_qpc_now();
            uint64_t exp = 0ULL;
            if (g_pacer_first_dirty_qpc.compare_exchange_strong(exp, inv_qpc_now, std::memory_order_relaxed)) {
                is_first_dirty_now = true;
                if (!timeline_3d_state().is_brush_down_active()) {
                    ULONG64 dcyc = 0ULL;
                    QueryThreadCycleTime(GetCurrentThread(), &dcyc);
                    g_pacer_first_dirty_cyc.store(dcyc, std::memory_order_relaxed);
                } else {
                    g_pacer_first_dirty_cyc.store(0ULL, std::memory_order_relaxed);
                }
                const UINT dm = g_cur_dispatch_msg.load(std::memory_order_relaxed);
                if (dm >= WM_MOUSEFIRST && dm <= WM_MOUSELAST) g_trig_mouse.fetch_add(1, std::memory_order_relaxed);
                else if (dm >= 0x7FF0u && dm <= 0x7FFFu)       g_trig_wt.fetch_add(1, std::memory_order_relaxed);
                else if (dm >= 0x0245u && dm <= 0x024Eu)       g_trig_ptr.fetch_add(1, std::memory_order_relaxed);
                else if (dm == 0x8002u)                        g_trig_8002.fetch_add(1, std::memory_order_relaxed);
                else if (dm == WM_TIMER)                       g_trig_tmr.fetch_add(1, std::memory_order_relaxed);
                else {
                    g_trig_oth.fetch_add(1, std::memory_order_relaxed);
                    g_trig_last_oth.store(dm, std::memory_order_relaxed);
                }
            }
        }
        if (is_ui_thread) {
            if (inv_qpc_now == 0ULL) inv_qpc_now = rb_qpc_now();
            const uint64_t exe_sz = g_sym_table.size_of_image()
                ? static_cast<uint64_t>(g_sym_table.size_of_image()) : 0x06800000ULL;
            g_slow_pin_rec.note_inv(
                inv_qpc_now, s_inv_qpc_freq,
                rect[0], rect[1], rect[2] - rect[0], rect[3] - rect[1],
                is_first_dirty_now, g_exe_base, g_exe_base + exe_sz);
        }
        g_pacer_dirty_pending.store(true, std::memory_order_release);
        g_e69_dirty_marks.fetch_add(1, std::memory_order_relaxed);
    }
}

// ============================================================================
// ENGINE 20 DETOUR: COMCTL32 Tooltip O(N^2) Storm Guard (0x141B42650)
// ============================================================================
static uint64_t __fastcall detour_tooltip_add(void* pw_win, const int32_t* rect) {
    if (g_live_enabled.load(std::memory_order_relaxed) && g_cfg.accel_tooltip_storm_guard && pw_win) {
        if (TooltipStormGuard::should_suppress(
                pw_win, g_cfg.tooltip_max_per_window, g_cfg.tooltip_burst_limit_100ms, GetTickCount64())) {
            if (g_cfg.enable_stats) {
                g_stats.tooltip_add_suppressed.fetch_add(1, std::memory_order_relaxed);
            }
            return 0; // Exact same return value CSP uses when GetTooltipHwnd() is NULL!
        }
        if (g_cfg.enable_stats) {
            g_stats.tooltip_add_allowed.fetch_add(1, std::memory_order_relaxed);
        }
    }
    return g_orig_tooltip_add(pw_win, rect);
}

// ============================================================================
// ENGINE 21a DETOUR: GetSlateDeviceUseScaling TTL Cache (0x140A22F60)
// ============================================================================
static int32_t __fastcall detour_get_slate_scaling() {
    if (g_live_enabled.load(std::memory_order_relaxed) && g_cfg.accel_pref_cache) {
        return g_pref_slate_cache.get_or_call(
            g_orig_get_slate, g_cfg.pref_cache_ttl_ms, g_stats, g_cfg.enable_stats);
    }
    return g_orig_get_slate();
}

// ============================================================================
// ENGINE 21b DETOUR: SQLiteConn::EnsureTableColumnsCached Bug Fix (0x143418CD0)
// ============================================================================
static void __fastcall detour_ensure_table_cols(void* conn, void* table_name, void* col_name) {
    if (g_live_enabled.load(std::memory_order_relaxed) && g_cfg.accel_schema_cache) {
        g_schema_fast_skip.run(g_orig_ensure_table_cols, conn, table_name, col_name, g_stats, g_cfg.enable_stats);
        return;
    }
    g_orig_ensure_table_cols(conn, table_name, col_name);
}

static void __fastcall detour_prefdb_drop_write1(void* pref_db, void* table_name) {
    g_pref_slate_cache.invalidate();
    g_schema_fast_skip.invalidate();
    g_orig_prefdb_drop_write1(pref_db, table_name);
}

static void __fastcall detour_prefdb_write2(void* pref_db, void* table_obj, void* table_name, int32_t mark_dirty) {
    if (mark_dirty != 0) {
        g_pref_slate_cache.invalidate();
        g_schema_fast_skip.invalidate();
    }
    g_orig_prefdb_write2(pref_db, table_obj, table_name, mark_dirty);
}

// ============================================================================
// ENGINE 22 DETOURS: Lock-Free boost::call_once Symbol ID (0x1419E58F0/870/8B0)
// ============================================================================
static uint32_t __fastcall detour_sym_id_get(void* sym_obj) {
    if (g_live_enabled.load(std::memory_order_relaxed) && g_cfg.accel_symbol_id) {
        return fast_sym_id_get(sym_obj, g_orig_sym_id_get);
    }
    return g_orig_sym_id_get(sym_obj);
}

static uint8_t __fastcall detour_sym_id_eq(void* sym_obj, uint32_t id) {
    if (g_live_enabled.load(std::memory_order_relaxed) && g_cfg.accel_symbol_id) {
        return fast_sym_id_eq(sym_obj, id, g_orig_sym_id_eq);
    }
    return g_orig_sym_id_eq(sym_obj, id);
}

static uint8_t __fastcall detour_sym_id_neq(void* sym_obj, uint32_t id) {
    if (g_live_enabled.load(std::memory_order_relaxed) && g_cfg.accel_symbol_id) {
        return fast_sym_id_neq(sym_obj, id, g_orig_sym_id_neq);
    }
    return g_orig_sym_id_neq(sym_obj, id);
}

// ============================================================================
// ENGINE 23 DETOUR: Zero-Atomic FindLayerItem (0x143723840)
// ============================================================================
static BoostSharedPtr* __fastcall detour_find_layer_item(
    void* self, BoostSharedPtr* out_sp, BoostSharedPtr* target_sp
) {
    if (g_live_enabled.load(std::memory_order_relaxed) && g_cfg.accel_find_layer_item) {
        return fast_find_layer_item(self, out_sp, target_sp, g_stats, g_cfg.enable_stats);
    }
    return g_orig_find_layer_item(self, out_sp, target_sp);
}

// ============================================================================
// ENGINE 24 DETOUR: Adaptive TTAS _mm_pause() SpinLock (0x1420F92E0)
// ============================================================================
static ScopedYieldLock* __fastcall detour_spinlock_lock(
    ScopedYieldLock* self, int32_t* mutex, int32_t try_only
) {
    if (g_live_enabled.load(std::memory_order_relaxed) && g_cfg.accel_spinlock_ttas && self && mutex) {
        return ttas_spinlock_acquire(
            self, mutex, try_only, g_cfg.spinlock_pause_spins, &g_stats, g_cfg.enable_stats
        );
    }
    return g_orig_spinlock(self, mutex, try_only);
}

static ScopedYieldLock* __fastcall detour_spinlock_uncond(
    ScopedYieldLock* self, int32_t* mutex
) {
    if (g_live_enabled.load(std::memory_order_relaxed) && g_cfg.accel_spinlock_ttas && self && mutex) {
        return ttas_spinlock_acquire(
            self, mutex, 0, g_cfg.spinlock_pause_spins, &g_stats, g_cfg.enable_stats
        );
    }
    return g_orig_spinlock_uncond(self, mutex);
}

static ScopedYieldLock* __fastcall detour_spinlock_retry_n(
    ScopedYieldLock* self, int32_t* mutex, int32_t unused_r8, int32_t max_retries
) {
    if (g_live_enabled.load(std::memory_order_relaxed) && g_cfg.accel_spinlock_ttas && self && mutex) {
        return ttas_spinlock_acquire_retry(
            self, mutex, unused_r8, max_retries, g_cfg.spinlock_pause_spins, &g_stats, g_cfg.enable_stats
        );
    }
    return g_orig_spinlock_retry(self, mutex, unused_r8, max_retries);
}

static bool get_active_layer_sp_seh(void** out_layer_ptr, void** out_layer_ctrl) noexcept;

static void ensure_active_layer_ancestors_cached() noexcept {
    if (!g_comp_cache.has_active_layer_ancestors()) {
        void* cur_layer_px = nullptr;
        void* cur_layer_ctrl = nullptr;
        if (get_active_layer_sp_seh(&cur_layer_px, &cur_layer_ctrl) && cur_layer_px) {
            g_comp_cache.set_active_layer_ancestors(cur_layer_px);
        }
    }
}

static ShiftLinePressureConfig current_shift_line_pressure_cfg(bool live_on) noexcept {
    return ShiftLinePressureConfig{
        live_on && g_cfg_ext.exp_shift_line_pressure,
        g_cfg_ext.shift_line_min_pressure_pct,
        g_cfg_ext.shift_line_max_pressure_pct,
        g_cfg_ext.shift_line_angle_snap,
        std::min<uint32_t>(g_cfg_ext.shift_line_snap_mod, 1u),
        ShiftLinePressureEngine::clamp_snap_deg_x10(g_cfg_ext.shift_line_snap_deg_x10)
    };
}

static void get_shift_line_cursor_screen_pt(double& out_x, double& out_y, double* out_thresh_px) noexcept {
    POINT pt{};
    if (GetCursorPos(&pt)) {
        out_x = static_cast<double>(pt.x);
        out_y = static_cast<double>(pt.y);
    } else {
        out_x = 0.0;
        out_y = 0.0;
    }
    if (out_thresh_px) {
        using GetDpiForWindowFn = UINT(WINAPI*)(HWND);
        static GetDpiForWindowFn s_get_dpi = reinterpret_cast<GetDpiForWindowFn>(
            GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForWindow"));
        double scale = 1.0;
        if (s_get_dpi) {
            const HWND fg = GetForegroundWindow();
            if (fg) {
                const UINT dpi = s_get_dpi(fg);
                if (dpi >= 96u && dpi <= 480u) {
                    scale = static_cast<double>(dpi) / 96.0;
                }
            }
        }
        *out_thresh_px = std::clamp(ShiftLinePressureEngine::kDeferredDragCommitScreenPx * scale, 24.0, 48.0);
    }
}

static int32_t replay_deferred_shift_mouse_down(
    void* self, void* ctx, const ShiftLineDeferredCommit& commit
) noexcept {
    int32_t down_handled = 0;
    int32_t down_end_cap = 0;
    ShiftLinePressureEngine::ScopedReplayShiftGate shift_gate(&shift_line_pressure_engine(), commit.tool_ctx);
    ShiftLineMouseSample down_sample{};
    down_sample.canvas_model = commit.canvas_model;
    down_sample.x            = commit.anchor_patch.x;
    down_sample.y            = commit.anchor_patch.y;
    down_sample.pressure     = commit.raw_peak_pressure;
    down_sample.device_type  = commit.anchor_patch.device_type;
    down_sample.is_preview   = 0;
    down_sample.timestamp_ms = commit.anchor_patch.timestamp_ms;

    double pre_px = 0.0, pre_py = 0.0;
    const auto pre_pq = csp_turbo::detail::query_csp_prev_pt0_seh(commit.canvas_model, &pre_px, &pre_py);
    shift_line_pressure_engine().on_mouse_down(down_sample, pre_pq, pre_px, pre_py);
    g_empty_eye_stroke_notified.store(false, std::memory_order_release);
    timeline_3d_state().on_brush_mouse_down();
    g_fast_canvas_pool.set_brush_warm(true);
    g_gpu_scene_gen.fetch_add(1, std::memory_order_release);
    g_gpu_tile_write_seq.fetch_add(1, std::memory_order_release);
    g_canvas_content_gen.fetch_add(1, std::memory_order_release);
    ensure_active_layer_ancestors_cached();
    (void)g_orig_brush_mouse_down(self, ctx, &down_handled, &down_end_cap);
    shift_line_pressure_engine().on_csp_mouse_down_end();
    return down_handled;
}

static uint64_t __fastcall detour_brush_mouse_down(void* self, void* ctx, void* ev, void* a4) {
    const bool live_on = g_live_enabled.load(std::memory_order_relaxed);
    const bool slp_on  = live_on && g_cfg_ext.exp_shift_line_pressure;
    const bool can_defer = slp_on &&
                           (g_orig_tool_ctx_is_mod_active != nullptr) &&
                           (g_orig_brush_draw_straight_line != nullptr) &&
                           (g_orig_stroke_finish_points != nullptr);
    double sx = 0.0, sy = 0.0;
    if (can_defer) {
        get_shift_line_cursor_screen_pt(sx, sy, nullptr);
    }
    if (shift_line_pressure_engine().try_begin_deferred_shift_down(self, ctx, sx, sy, can_defer)) {
        csp_turbo::detail::write_out_handled_seh(ev, 1);
        return 0;
    }

    const auto slp_cfg = current_shift_line_pressure_cfg(live_on);
    ShiftLineMouseEventPatch immediate_snap_patch{};
    const bool use_immediate_snap = slp_on &&
        shift_line_pressure_engine().try_prepare_immediate_angle_snap(self, ctx, slp_cfg, &immediate_snap_patch);
    ShiftLinePressureEngine::ScopedMouseEventPatch immediate_snap_guard(
        use_immediate_snap ? ctx : nullptr, immediate_snap_patch, /*patch_timestamp=*/false);

    if (slp_on) {
        shift_line_pressure_engine().on_csp_mouse_down(ctx);
    }
    g_empty_eye_stroke_notified.store(false, std::memory_order_release);
    timeline_3d_state().on_brush_mouse_down();
    if (live_on) g_fast_canvas_pool.set_brush_warm(true);
    g_gpu_scene_gen.fetch_add(1, std::memory_order_release);
    g_gpu_tile_write_seq.fetch_add(1, std::memory_order_release);
    g_canvas_content_gen.fetch_add(1, std::memory_order_release);
    ensure_active_layer_ancestors_cached();
    const uint64_t ret = g_orig_brush_mouse_down(self, ctx, ev, a4);
    if (slp_on) {
        shift_line_pressure_engine().on_csp_mouse_down_end();
    }
    return ret;
}

static uint64_t __fastcall detour_brush_mouse_drag(void* self, void* ctx, void* ev, void* a4) {
    const bool live_on = g_live_enabled.load(std::memory_order_relaxed);
    const auto slp_cfg = current_shift_line_pressure_cfg(live_on);
    if (shift_line_pressure_engine().has_deferred()) {
        double sx = 0.0, sy = 0.0, thresh = ShiftLinePressureEngine::kDeferredDragCommitScreenPx;
        get_shift_line_cursor_screen_pt(sx, sy, &thresh);
        ShiftLineDeferredCommit commit{};
        const auto act = shift_line_pressure_engine().on_csp_deferred_drag(
            self, ctx, sx, sy, thresh, slp_cfg, &commit);
        if (act == ShiftLinePressureEngine::DeferredDragAction::Swallow ||
            act == ShiftLinePressureEngine::DeferredDragAction::CancelledSwallow) {
            return 0;
        }
        if (act == ShiftLinePressureEngine::DeferredDragAction::CommitAndForward) {
            int32_t down_handled = 0;
            {
                ShiftLinePressureEngine::ScopedMouseEventPatch ev_patch(ctx, commit.anchor_patch, /*patch_timestamp=*/true);
                down_handled = replay_deferred_shift_mouse_down(self, ctx, commit);
            }
            if (down_handled == 0) {
                shift_line_pressure_engine().abort_active_stroke();
                g_fast_canvas_pool.set_brush_warm(false);
                timeline_3d_state().on_brush_mouse_up();
                return 0;
            }
            // Fall through with original ctx restored to forward this MouseDrag seamlessly.
        }
    }
    if (slp_cfg.enabled) {
        shift_line_pressure_engine().on_csp_mouse_drag(ctx);
    }
    return g_orig_brush_mouse_drag(self, ctx, ev, a4);
}

static uint64_t __fastcall detour_brush_mouse_up(void* self, void* ctx, void* ev, void* a4) {
    const bool live_on = g_live_enabled.load(std::memory_order_relaxed);
    const auto slp_cfg = current_shift_line_pressure_cfg(live_on);
    if (shift_line_pressure_engine().has_deferred()) {
        ShiftLineDeferredCommit commit{};
        const auto act = shift_line_pressure_engine().on_csp_deferred_up(self, ctx, slp_cfg, &commit);
        if (act == ShiftLinePressureEngine::DeferredUpAction::CancelledSwallow) {
            // r8 (ev) is ToolDispatcher's out_end_capture (0x2B19576): write 1 to release capture cleanly.
            csp_turbo::detail::write_out_handled_seh(ev, 1);
            return 0;
        }
        if (act == ShiftLinePressureEngine::DeferredUpAction::CommitAndFinish) {
            ShiftLinePressureEngine::ScopedMouseEventPatch ev_patch(ctx, commit.anchor_patch, /*patch_timestamp=*/true);
            const int32_t down_handled = replay_deferred_shift_mouse_down(self, ctx, commit);
            if (down_handled == 0) {
                shift_line_pressure_engine().abort_active_stroke();
                g_fast_canvas_pool.set_brush_warm(false);
                timeline_3d_state().on_brush_mouse_up();
                ev_patch.restore_now();
                csp_turbo::detail::write_out_handled_seh(ev, 1);
                return 0;
            }
            // Keep Point B coordinates/clamped pressure pinned while restoring real monotonic up timestamp
            // so MouseUp finishes cleanly at the anchor point without a nib-slip tail.
            ShiftLineMouseEventPatch up_patch = commit.anchor_patch;
            up_patch.timestamp_ms = ev_patch.saved.timestamp_ms;
            (void)csp_turbo::detail::patch_csp_mouse_event_seh(ctx, up_patch, /*patch_timestamp=*/true);

            ShiftLineMouseSample up_sample{};
            up_sample.canvas_model = commit.canvas_model;
            up_sample.x            = commit.anchor_patch.x;
            up_sample.y            = commit.anchor_patch.y;
            up_sample.pressure     = 0.0;
            up_sample.device_type  = commit.anchor_patch.device_type;
            up_sample.is_preview   = 0;
            up_sample.timestamp_ms = ev_patch.saved.timestamp_ms;
            shift_line_pressure_engine().on_mouse_up(up_sample);

            ++t_in_raster_commit_depth;
            const uint64_t ret = g_orig_brush_mouse_up(self, ctx, ev, a4);
            --t_in_raster_commit_depth;
            shift_line_pressure_engine().on_csp_mouse_up_post(commit.canvas_model);
            g_fast_canvas_pool.set_brush_warm(false);
            timeline_3d_state().on_brush_mouse_up();
            g_gpu_scene_gen.fetch_add(1, std::memory_order_release);
            g_gpu_tile_write_seq.fetch_add(1, std::memory_order_release);
            g_canvas_content_gen.fetch_add(1, std::memory_order_release);
            g_empty_eye_stroke_notified.store(false, std::memory_order_release);
            empty_eye_on_content_changed();
            return ret;
        }
    }

    const void* up_canvas_model = nullptr;
    if (slp_cfg.enabled) {
        shift_line_pressure_engine().on_csp_mouse_up(ctx, &up_canvas_model);
    }
    ensure_active_layer_ancestors_cached();
    ++t_in_raster_commit_depth;
    const uint64_t ret = g_orig_brush_mouse_up(self, ctx, ev, a4);
    --t_in_raster_commit_depth;
    if (slp_cfg.enabled) {
        shift_line_pressure_engine().on_csp_mouse_up_post(up_canvas_model);
    }
    g_fast_canvas_pool.set_brush_warm(false);
    timeline_3d_state().on_brush_mouse_up();
    g_gpu_scene_gen.fetch_add(1, std::memory_order_release);
    g_gpu_tile_write_seq.fetch_add(1, std::memory_order_release);
    g_canvas_content_gen.fetch_add(1, std::memory_order_release);
    g_empty_eye_stroke_notified.store(false, std::memory_order_release);
    empty_eye_on_content_changed();
    return ret;
}

static int32_t __fastcall detour_tool_ctx_is_modifier_active(void* tool_ctx, int32_t mod_id) {
    if (tool_ctx && !g_modkey_tool_mgr.load(std::memory_order_relaxed)) {
        g_modkey_tool_mgr.store(tool_ctx, std::memory_order_release);
    }
    return shift_line_pressure_engine().detour_csp_is_modifier_active(
        g_orig_tool_ctx_is_mod_active, tool_ctx, mod_id);
}

static void* __fastcall detour_brush_draw_straight_line(void* stroke_tool, void* params, void* prev_pt, void* dirty_rect) {
    const auto slp_cfg = current_shift_line_pressure_cfg(g_live_enabled.load(std::memory_order_relaxed));
    return shift_line_pressure_engine().detour_csp_draw_straight_line(
        g_orig_brush_draw_straight_line, stroke_tool, params, prev_pt, dirty_rect, slp_cfg);
}

static void __fastcall detour_stroke_finish_points(void* stroke, void* out_bbox) {
    shift_line_pressure_engine().detour_csp_finish_points(g_orig_stroke_finish_points, stroke, out_bbox);
}

static ToolVtableSet current_modkey_tool_vtables() noexcept;

static void __fastcall detour_brush_update_straight_line_preview(void* brush_tool, void* mouse_event) {
    const bool live_on = g_live_enabled.load(std::memory_order_relaxed) && g_cfg.enabled;
    const auto slp_cfg = current_shift_line_pressure_cfg(live_on);
    shift_line_pressure_engine().detour_csp_update_straight_line_preview(
        g_orig_brush_update_sl_preview, brush_tool, mouse_event, slp_cfg);
}

static void __fastcall detour_tool_mgr_update_cursor(void* tool_mgr, void* mouse_event) {
    g_orig_tool_mgr_update_cursor(tool_mgr, mouse_event);
    if (!g_orig_brush_update_sl_preview || !tool_mgr || !mouse_event) return;
    const bool live_on = g_live_enabled.load(std::memory_order_relaxed) && g_cfg.enabled;
    const auto slp_cfg = current_shift_line_pressure_cfg(live_on);
    void* active_tool = nullptr;
    uintptr_t active_vt = 0u;
    if (!csp_turbo::detail::resolve_csp_active_tool_from_mgr_seh(tool_mgr, &active_tool, &active_vt)) {
        return;
    }
    const uint8_t kind_flags = CspToolVdataResolver::classify_vtable(active_vt, current_modkey_tool_vtables());
    if ((kind_flags & kToolKindBrush) == 0u) return;
    if (shift_line_pressure_engine().should_refresh_preview_on_cursor_update(
            tool_mgr, mouse_event, active_tool, slp_cfg)) {
        ShiftLinePressureEngine::ScopedPreviewRefreshGuard guard(&shift_line_pressure_engine());
        detour_brush_update_straight_line_preview(active_tool, mouse_event);
    }
}

static int32_t* __fastcall detour_tb_place_buttons(
    void* view, int32_t* out_size, const int32_t* layout_rc,
    int32_t btn_w, int32_t btn_h, int32_t apply, int32_t arg6
) noexcept {
    return g_cmdbar_groups.on_place_buttons(
        g_orig_tb_place_buttons, view, out_size, layout_rc, btn_w, btn_h, apply, arg6,
        current_cmdbar_groups_cfg());
}

static void __fastcall detour_tb_notify_changed(void* model, int32_t flag, int32_t set_idx) noexcept {
    g_orig_tb_notify_changed(model, flag, set_idx);
    g_cmdbar_groups.on_model_notify_changed_post(model, current_cmdbar_groups_cfg());
}

static void __fastcall detour_tb_save_default(void* model, int32_t only_if_dirty) noexcept {
    g_orig_tb_save_default(model, only_if_dirty);
    g_cmdbar_groups.on_model_save_default_post(model, current_cmdbar_groups_cfg());
}

static void __fastcall detour_set_param_slength(
    void* tm, int32_t prop_id, int32_t shift_flag, const void* slength_ptr
) {
    const bool on = g_live_enabled.load(std::memory_order_relaxed) &&
                    g_cfg.enabled && g_cfg_ext.exp_brush_size_lock;
    g_brush_size_lock.on_set_param_slength(
        g_orig_set_param_slength, g_orig_tool_prop_notify,
        tm, prop_id, shift_flag, slength_ptr, on);
}

static void __fastcall detour_set_param_slength_on_vdata(
    void* tm, int32_t prop_id, BoostSharedPtr* vd_byval, const void* slength_ptr
) {
    const bool on = g_live_enabled.load(std::memory_order_relaxed) &&
                    g_cfg.enabled && g_cfg_ext.exp_brush_size_lock;
    g_brush_size_lock.on_set_param_slength_on_vdata(
        g_orig_set_param_slength_vd, g_orig_tool_prop_notify,
        tm, prop_id, vd_byval, slength_ptr, on);
}

static void __fastcall detour_brush_size_change_drag(
    void* self, void* ctx, int32_t* out_done
) {
    const bool on = g_live_enabled.load(std::memory_order_relaxed) &&
                    g_cfg.enabled && g_cfg_ext.exp_brush_size_lock;
    g_brush_size_lock.on_brush_size_change_drag(
        g_orig_brush_size_drag, self, ctx, out_done, on);
}

static void __fastcall detour_tool_opt_ctrl_do_layout(void* self) {
    const bool on = g_live_enabled.load(std::memory_order_relaxed) &&
                    g_cfg.enabled && g_cfg_ext.exp_brush_size_lock;
    g_brush_size_lock.on_tool_opt_ctrl_do_layout(g_orig_tool_opt_do_layout, self, on);
}

static int32_t __fastcall detour_booth_on_drop_view(void* booth_this, void* drop_evt) {
    const bool on = g_live_enabled.load(std::memory_order_relaxed) &&
                    g_cfg.enabled && g_cfg_ext.exp_vertical_panel_dock;
    g_vertical_panel_dock.set_min_pane_width(g_cfg_ext.vertical_panel_dock_min_width);
    return g_vertical_panel_dock.on_booth_drop_view(g_orig_booth_ondrop, booth_this, drop_evt, on);
}

static void __fastcall detour_booth_execute_drop(
    void* source_booth, vpanel::BoostSp* dragged_view_byval,
    const int32_t* drag_rect, const void* drop_result
) {
    const bool on = g_live_enabled.load(std::memory_order_relaxed) &&
                    g_cfg.enabled && g_cfg_ext.exp_vertical_panel_dock;
    g_vertical_panel_dock.set_min_pane_width(g_cfg_ext.vertical_panel_dock_min_width);
    g_vertical_panel_dock.on_booth_execute_drop(
        g_orig_booth_execdrop, source_booth, dragged_view_byval, drag_rect, drop_result, on);
}

static void __fastcall detour_dock_on_child_removed(void* dock_this, vpanel::BoostSp* removed_child_byval) {
    const bool on = g_live_enabled.load(std::memory_order_relaxed) &&
                    g_cfg.enabled && g_cfg_ext.exp_vertical_panel_dock;
    g_vertical_panel_dock.on_dock_child_removed(g_orig_dock_childrem, dock_this, removed_child_byval, on);
}

static void __fastcall detour_booth_set_collapse_state(void* booth_this, int32_t new_state) {
    const bool on = g_live_enabled.load(std::memory_order_relaxed) &&
                    g_cfg.enabled && g_cfg_ext.exp_vertical_panel_dock;
    g_vertical_panel_dock.on_booth_set_collapse_state(g_orig_booth_set_collapse, booth_this, new_state, on);
}

// ============================================================================
// ENGINE 26 DETOUR: Scanline-Coherent AVX2 Nearest/Affine Viewport Resampler (0x14343AD50)
// ============================================================================
static void __fastcall detour_viewport_nearest(
    void*          dst_lock,
    const int32_t* dst_rect,
    const int32_t* dst_offset,
    void*          src_lock,
    const double*  matrix6,
    const void*    bg_info,
    int32_t        filter_size,
    int32_t        clamp_mode,
    int32_t        half_pixel_center
) {
    rb_mark_pfor_bit(2u);
    ScopedRbSubTimer rb_sub(&tl_rf.top_vp_ticks);
    ScopedPureUiOverlayOp vp_guard;
    if (g_live_enabled.load(std::memory_order_relaxed) && g_cfg.accel_viewport_nearest) {
        if (g_viewport_nearest.try_run(
                dst_lock, dst_rect, dst_offset, src_lock, matrix6, bg_info,
                clamp_mode, half_pixel_center, g_stats, g_cfg.enable_stats)) {
            return;
        }
    }
    g_orig_viewport_nearest(
        dst_lock, dst_rect, dst_offset, src_lock, matrix6, bg_info,
        filter_size, clamp_mode, half_pixel_center
    );
}

// v3.7.34 ENGINE 26 LIVE DETOUR: TransformBltFunctor<4,8,0,0,0,0> (0x1434CE130 — live pan/zoom nearest!)
static void __fastcall detour_viewport_nearest_live(
    void*          dst_lock,
    const int32_t* dst_rect,
    const int32_t* dst_offset,
    void*          src_lock,
    const double*  matrix6,
    const void*    bg_info,
    int32_t        filter_size,
    int32_t        clamp_mode,
    int32_t        half_pixel_center
) {
    rb_mark_pfor_bit(2u);
    ScopedRbSubTimer rb_sub(&tl_rf.top_vp_ticks);
    ScopedPureUiOverlayOp vp_guard;
    if (g_live_enabled.load(std::memory_order_relaxed) && g_cfg.accel_viewport_nearest) {
        if (g_viewport_nearest.try_run(
                dst_lock, dst_rect, dst_offset, src_lock, matrix6, bg_info,
                clamp_mode, half_pixel_center, g_stats, g_cfg.enable_stats)) {
            thread_local uint32_t tl_nl = 0;
            if (tl_nl == 0u || (++tl_nl & 31u) == 0u) {
                g_vp_nearest_live_calls.fetch_add((tl_nl == 0u) ? 1u : 32u, std::memory_order_relaxed);
                if (tl_nl == 0u) ++tl_nl;
            }
            return;
        }
    }
    g_orig_viewport_nearest_live(
        dst_lock, dst_rect, dst_offset, src_lock, matrix6, bg_info,
        filter_size, clamp_mode, half_pixel_center
    );
}

// ============================================================================
// ENGINE 27 DETOURS: Lock-Striped Virtual Memory Tile Slab Pool (0x1420FD360 / 0x1420FD380)
// Note: detour_virt_free_wrap NEVER calls trampoline (0x1420FD380 ends in RIP-rel jmp)!
// ============================================================================
static void* __fastcall detour_virt_alloc_wrap(int32_t size) {
    thread_local uint32_t tl_va_mp_seq = 0;
    if ((++tl_va_mp_seq & 255u) == 0u) enforce_mem_pressure(false);
    const bool active = g_live_enabled.load(std::memory_order_relaxed) &&
                        g_cfg.accel_tile_slab_pool &&
                        !g_mem_pressure.pause_slab_pool();
    return g_slab_pool.alloc(size, active, &g_stats, g_cfg.enable_stats);
}

static BOOL __fastcall detour_virt_free_wrap(void* ptr) {
    thread_local uint32_t tl_vf_mp_seq = 0;
    if ((++tl_vf_mp_seq & 255u) == 0u) enforce_mem_pressure(false);
    const bool active = g_live_enabled.load(std::memory_order_relaxed) &&
                        g_cfg.accel_tile_slab_pool &&
                        !g_mem_pressure.pause_slab_pool();
    return g_slab_pool.free(ptr, active, &g_stats, g_cfg.enable_stats);
}

// Engine 27v3 (v3.7.51): TileCursor::LockCurrentTile (0x1434AE200) read-only scratch zero-skip!
// Verified by disassembly of 0x1434AE200 + 0x143455C90: when is_write == 0 (read-only lock),
// TileEntry::LockRead NEVER allocates a new TileEntry, and both VirtAlloc calls inside
// LockCurrentTile (fallback [cursor+0x30] + 1-bit->8-bit conversion buf) are either unused
// or immediately overwritten byte-for-byte by FillTileDefault / Unpack1BitTo8Bit!
static void __fastcall detour_tile_cursor_lock_current(void* cursor, void* offscreen, int32_t is_write) {
    const bool skip_zero = (is_write == 0) &&
        g_live_enabled.load(std::memory_order_relaxed) &&
        g_cfg.accel_tile_slab_pool &&
        g_cfg_ext.exp_brush_draw_turbo;
    ScopedSkipVirtAllocZero zero_guard(skip_zero);
    g_orig_tile_cursor_lock(cursor, offscreen, is_write);
}

// ============================================================================
// ENGINE 15 v4 WRITE-INVALIDATOR: TileEntry::UnlockWrite (0x14343DEB0)
// Replaces exact 32-byte body (never calls trampoline!) to bump tile write gen
// on every brush/fill/undo pixel write with ZERO overhead on read-only playback!
// ============================================================================
static void __fastcall detour_tile_unlock_write(uint8_t* te) {
    if (te) {
        // Engine 39v4 (v3.7.47): Maintain O(1) TileCleanClearTable strictly BEFORE releasing
        // CSP's exclusive per-tile RW lock at [te+0x28] -> 100% linearizable, zero race!
        if (te == tl_clean_clear_te) {
            const uintptr_t tb_ptr  = *reinterpret_cast<const uintptr_t*>(te + 0x38);
            const uintptr_t tb_ctrl = *reinterpret_cast<const uintptr_t*>(te + 0x40);
            g_tile_clean_table.mark_clean(te, tb_ptr, tb_ctrl, tl_clean_clear_alpha, tl_clean_clear_flags);
            tl_clean_clear_te = nullptr;
        } else {
            g_tile_clean_table.invalidate(te);
        }
        // v3.5.16 / v3.8.7: ONLY bump tile_write_gen on real user/tool writes OUTSIDE composite/3D
        // AND outside pure UI/Timeline/WM_PAINT offscreen repaints (including worker threads)!
        // Lazy Vector/Text/Mipmap/3D writes and Timeline/UI offscreen paints never drift the
        // write generation or falsely trip is_active_brush_stroke(150ms) during Timeline panning!
        const bool in_pure_ui_op =
            (t_in_pure_ui_overlay_op > 0) ||
            (g_in_parallel_for && g_in_pure_ui_overlay_op_active.load(std::memory_order_relaxed) > 0) ||
            tl_rf.active;
        if (t_in_composite_or_3d == 0 && !in_pure_ui_op) {
            const bool in_vp_op =
                (t_in_canvas_viewport_op > 0) ||
                (g_in_parallel_for && g_in_canvas_viewport_op_active.load(std::memory_order_relaxed) > 0);
            const bool brush_down_now = timeline_3d_state().is_brush_down_active();
            // Issue #93: doc_te_ranges_ contains strictly Level-0 document layer TileEntry[] arrays
            // (never UI/Timeline/window_off/LOD1+ mipmaps), so a confirmed range hit is ALWAYS a real
            // layer pixel write even when CSP writes via CompositeRect/CopyRectSimple/ClearRect/FillRect
            // (which enter ScopedCanvasViewportOp).
            if (g_gpu_playback.is_doc_tile_confirmed(te) ||
                (!in_vp_op && (g_gpu_playback.might_be_doc_tile(te) || brush_down_now))) {
                g_gpu_tile_write_seq.fetch_add(1, std::memory_order_release);
                if (brush_down_now) {
                    g_gpu_last_brush_write_ms.store(GetTickCount64(), std::memory_order_relaxed);
                }
            }
            if (!g_gpu_canvas_write_dirty.load(std::memory_order_relaxed)) {
                g_gpu_canvas_write_dirty.store(true, std::memory_order_release);
                g_canvas_content_gen.fetch_add(1, std::memory_order_release);
            }
            if (g_comp_cache.needs_tile_write_gen()) {
                bump_tile_write_gen(te);
            }
            timeline_3d_state().on_outside_tile_write(te, in_vp_op);
            g_file_history.on_tile_lock_write(te);
            empty_eye_on_tile_write(te, brush_down_now);
        }
        if (g_cfg.enable_stats) {
            thread_local uint32_t tl_tile_writes = 0;
            if ((++tl_tile_writes & 255u) == 0u) {
                g_stats.tile_write_invalidations.fetch_add(256u, std::memory_order_relaxed);
            }
        }
        g_gpu_bicubic.on_tile_unlock_write(te);
        g_fn_tb_unlock(te + 0x38);
        g_fn_rw_unlock(te + 0x28);
    }
}

// ============================================================================
// FEATURE 1 DETOURS: Native "Turbo" Section in CSP Preferences (Ctrl+K)
// ============================================================================
static std::mutex g_async_ini_mtx;
static TurboConfig g_async_ini_pending_cfg{};
static std::atomic<bool> g_async_ini_dirty{false};
static TurboConfigExt    g_async_ini_pending_ext{};
static std::atomic<bool> g_async_ini_running{false};

static DWORD WINAPI async_ini_save_proc(LPVOID) {
    while (true) {
        Sleep(120); // coalesce rapid checkbox/edit changes
        if (!g_async_ini_dirty.exchange(false, std::memory_order_acq_rel)) {
            g_async_ini_running.store(false, std::memory_order_release);
            if (!g_async_ini_dirty.load(std::memory_order_acquire)) break;
            if (g_async_ini_running.exchange(true, std::memory_order_acq_rel)) break;
            continue;
        }
        TurboConfig snap{};
        TurboConfigExt snap_ext{};
        {
            std::lock_guard<std::mutex> lk(g_async_ini_mtx);
            snap     = g_async_ini_pending_cfg;
            snap_ext = g_async_ini_pending_ext;
        }
        save_config_to_ini(snap, paths::ini_primary_path(), &snap_ext);
        if (_wcsicmp(paths::ini_primary_path(), paths::ini_fallback_path()) != 0 &&
            GetFileAttributesW(paths::ini_fallback_path()) != INVALID_FILE_ATTRIBUTES) {
            save_config_to_ini(snap, paths::ini_fallback_path(), &snap_ext);
        }
    }
    return 0;
}

static void schedule_async_ini_save(const TurboConfig& cfg) {
    {
        std::lock_guard<std::mutex> lk(g_async_ini_mtx);
        g_async_ini_pending_cfg = cfg;
        g_async_ini_pending_ext = g_cfg_ext;
    }
    g_async_ini_dirty.store(true, std::memory_order_release);
    if (!g_async_ini_running.exchange(true, std::memory_order_acq_rel)) {
        HANDLE h = CreateThread(nullptr, 0, async_ini_save_proc, nullptr, 0, nullptr);
        if (h) CloseHandle(h);
        else g_async_ini_running.store(false, std::memory_order_release);
    }
}

static void commit_prefs_from_ui(
    const TurboConfig& new_cfg,
    const std::vector<ToolAssignmentRule>& new_rules,
    bool rules_dirty
) {
    const bool prev_enabled = g_cfg.enabled;
    const bool prev_comp    = g_cfg.accel_composite_cache;
    const bool prev_pan     = g_cfg.exp_panning_folder_cache;
    const bool prev_slab    = g_cfg.accel_tile_slab_pool;

    g_cfg = new_cfg;
    g_cfg.toggle_vk = 0; // Keep Gen-0 legacy poller permanently disarmed
    g_comp_cache.set_budget_mb(g_cfg.composite_cache_mb);
    g_slab_pool.set_budget_mb(g_cfg.tile_slab_pool_mb);
    g_file_history.update_config(g_cfg);
    GlStateShadowTurbo::update_config(
        g_cfg.accel_gl_state_shadow, g_cfg.accel_gl_readpixels_flush, g_cfg.enable_stats
    );
    if (!g_cfg_ext.exp_render3d_tile_cache) {
        g_render3d_cache.clear();
    }
    g_smart_fill.on_settings_changed(
        g_cfg.enabled && g_cfg.feature_smart_fill && g_cfg_ext.exp_smart_fill_retro_unfill,
        g_cfg_ext.smart_fill_gap_suggestions != 0u
    );

    if ((prev_comp && !g_cfg.accel_composite_cache) || (prev_pan != g_cfg.exp_panning_folder_cache)) {
        g_comp_cache.clear();
        if (g_active_gen_cb.on_clear_caches) g_active_gen_cb.on_clear_caches();
        g_stats.comp_cache_bytes.store(0, std::memory_order_relaxed);
        g_stats.comp_cache_entries.store(0, std::memory_order_relaxed);
    }
    if (prev_slab && !g_cfg.accel_tile_slab_pool) {
        g_slab_pool.drain();
        g_stats.slab_pool_bytes.store(0, std::memory_order_relaxed);
    }
    if (!g_cfg.smooth_zoom_rotate || !g_cfg.enabled) {
        if (g_active_gen_cb.on_cancel_smooth) g_active_gen_cb.on_cancel_smooth();
        else g_smooth_viewport.cancel_on_ui_thread();
    }
    if (rules_dirty) {
        g_auto_tool.set_rules_and_save(new_rules);
    }
    g_expanded_actions.set_toast_enabled(g_cfg_ext.expanded_actions_toast);
    if (g_cfg.enabled != prev_enabled) {
        apply_live_toggle(g_cfg.enabled, true);
    } else {
        const bool live_on = g_live_enabled.load(std::memory_order_relaxed) && g_cfg.enabled;
        g_cmdbar_groups.on_settings_changed(current_cmdbar_groups_cfg());
        g_temp_loop.on_settings_changed(live_on && g_cfg_ext.feature_temp_loop);
        e83_sync_settings();
        g_brush_size_lock.on_settings_changed(live_on && g_cfg_ext.exp_brush_size_lock);
        g_vertical_panel_dock.on_settings_changed(live_on && g_cfg_ext.exp_vertical_panel_dock);
        empty_eye_on_settings_changed();
        if (!live_on || !g_cfg_ext.exp_shift_line_pressure) {
            shift_line_pressure_engine().cancel_deferred();
        }
        if (!live_on || !g_cfg_ext.exp_layer_select_popup) {
            g_layer_select_popup.hide_now(g_ui_tid.load(std::memory_order_relaxed));
        }
        g_gpu_bicubic.configure(g_cfg_ext.gpu_resample_adapter_idx, g_cfg_ext.gpu_resample_vram_mb);
        if (!live_on || !g_cfg_ext.exp_bicubic_resample_avx2 || !g_cfg_ext.exp_gpu_bicubic_resample) {
            g_gpu_bicubic.reset_caches();
        }
        g_gpu_playback.configure(
            live_on && g_cfg_ext.exp_gpu_playback,
            g_cfg_ext.gpu_playback_vram_mb,
            g_cfg_ext.gpu_playback_first_frame_ms,
            g_d3d11_presenter,
            g_cfg_ext.gpu_playback_feature_mask,
            g_cfg_ext.gpu_playback_lut_vram_mb,
            g_cfg_ext.gpu_playback_mat_budget_ms
        );
        refresh_title_tag();
    }

    // Persist asynchronously off the UI thread (0.00ms UI stall, <0.5ms atomic single write!)
    schedule_async_ini_save(g_cfg);
}

// v3.5.14: CSP Turbo removed from File -> Preferences (all settings live in Window -> CSP Turbo -> Turbo Settings tab).
// Pure pass-through detours used only when hot-reloading over an older Gen 0 that had hooked Preferences.
static int32_t __fastcall detour_pref_domodal(BoostSharedPtr* pItemsVecByVal, int32_t* pSelectedCatId) {
    return g_orig_pref_domodal(pItemsVecByVal, pSelectedCatId);
}

static void __fastcall detour_pref_layout_init(void* self, BoostSharedPtr* pDlgByVal, int32_t initCatId) {
    g_orig_pref_layout(self, pDlgByVal, initCatId);
}

static void __fastcall detour_pref_update_page(void* self) {
    g_orig_pref_update_page(self);
}

// ============================================================================
// FEATURE 11 DETOURS: Expanded Auto-Actions (Layer Selection + Shortcut Menu)
// ============================================================================
static std::atomic<void*> g_last_canvas_model{nullptr};
static std::atomic<void*> g_last_layer_mgr{nullptr};

static constexpr size_t   kMaxTurboShortcutActions = 64;
alignas(8) static uint8_t g_turbo_action_evt_bufs[kMaxTurboShortcutActions][0x28]{};
static uint32_t           g_turbo_action_evt_ids[kMaxTurboShortcutActions]{};
static char               g_turbo_action_evt_names[kMaxTurboShortcutActions][32]{};
static std::atomic<bool>  g_turbo_action_evts_ready{false};

static void ensure_turbo_action_evt_ids_registered() noexcept {
    if (g_turbo_action_evts_ready.load(std::memory_order_acquire)) return;
    using EvtIdRegFn = void*(__fastcall*)(void*, const char*, const char*, int32_t);
    using EvtIdGetFn = uint32_t(__fastcall*)(const void*);
    auto fn_reg = g_sym_table.helper_fn<EvtIdRegFn>("EvtId::Register");
    auto fn_get = g_sym_table.helper_fn<EvtIdGetFn>("EvtId::Get");
    if (!fn_reg || !fn_get) return;
    static constexpr char kCmdGuid[] = "742DEA58-ED6B-4402-BC11-20DFC6D08040";
    __try {
        for (size_t i = 0; i < kMaxTurboShortcutActions; ++i) {
            std::snprintf(g_turbo_action_evt_names[i], sizeof(g_turbo_action_evt_names[i]),
                          "cspturbo_action_%zu", i);
            fn_reg(g_turbo_action_evt_bufs[i], kCmdGuid, g_turbo_action_evt_names[i], 1);
            g_turbo_action_evt_ids[i] = fn_get(g_turbo_action_evt_bufs[i]);
        }
        g_turbo_action_evts_ready.store(true, std::memory_order_release);
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

static bool append_turbo_actions_to_auto_action_menu_seh(
    void*                                   root_menu_ptr,
    const std::vector<ExpandedAutoAction>&  acts
) noexcept {
    if (!root_menu_ptr || acts.empty()) return false;
    ensure_turbo_action_evt_ids_registered();
    if (!g_turbo_action_evts_ready.load(std::memory_order_acquire)) return false;

    using OpNewFn       = void*(__fastcall*)(size_t);
    using MenuCtorFn    = void*(__fastcall*)(void*);
    using MenuWrapSpFn  = BoostSharedPtr*(__fastcall*)(BoostSharedPtr*, void*);
    using ItemCreateFn  = BoostSharedPtr*(__fastcall*)(BoostSharedPtr*, uint32_t, const void*, uint32_t);
    using ItemSetSubFn  = void(__fastcall*)(void*, BoostSharedPtr*);
    using MenuAddItemFn = void(__fastcall*)(void*, BoostSharedPtr*);
    using PWStrDefFn    = void*(__fastcall*)(void*);
    using PWStrUtf16Fn  = void(__fastcall*)(void*, const wchar_t*, int32_t);
    using Void1Fn       = void(__fastcall*)(void*);

    auto fn_op_new      = g_sym_table.helper_fn<OpNewFn>("OperatorNew");
    auto fn_menu_ctor   = g_sym_table.helper_fn<MenuCtorFn>("PWMenu::Ctor");
    auto fn_menu_wrap   = g_sym_table.helper_fn<MenuWrapSpFn>("PWMenu::WrapSharedPtr");
    auto fn_item_create = g_sym_table.helper_fn<ItemCreateFn>("PWMenuItem::Create");
    auto fn_set_sub     = g_sym_table.helper_fn<ItemSetSubFn>("PWMenuItem::SetSubMenu");
    auto fn_add_item    = g_sym_table.helper_fn<MenuAddItemFn>("PWMenu::AddItem");
    auto fn_str_def     = g_sym_table.helper_fn<PWStrDefFn>("PWString::CtorDefault");
    auto fn_str_utf16   = g_sym_table.helper_fn<PWStrUtf16Fn>("PWString::AssignUtf16");
    auto fn_str_dtor    = g_sym_table.helper_fn<Void1Fn>("PWString::Dtor");
    auto fn_sp_dtor     = g_sym_table.helper_fn<Void1Fn>("SharedPtr::Dtor");
    if (!fn_op_new || !fn_menu_ctor || !fn_menu_wrap || !fn_item_create ||
        !fn_set_sub || !fn_add_item || !fn_str_def || !fn_str_utf16 || !fn_str_dtor || !fn_sp_dtor) {
        return false;
    }

    const size_t n = std::min(acts.size(), kMaxTurboShortcutActions);
    __try {
        void* sub_raw = fn_op_new(0x20);
        if (!sub_raw) return false;
        fn_menu_ctor(sub_raw);

        BoostSharedPtr sub_sp{ nullptr, nullptr };
        fn_menu_wrap(&sub_sp, sub_raw);
        if (!sub_sp.ptr || !sub_sp.ctrl) return false;

        // Category folder item: "Turbo+ Actions"
        alignas(16) uint8_t cat_str[64]{};
        fn_str_def(cat_str);
        static constexpr wchar_t kCatLabel[] = L"Turbo+ Actions";
        fn_str_utf16(cat_str, kCatLabel, static_cast<int32_t>(sizeof(kCatLabel) / sizeof(wchar_t) - 1));
        BoostSharedPtr cat_sp{ nullptr, nullptr };
        fn_item_create(&cat_sp, 0u, cat_str, 0u);
        fn_str_dtor(cat_str);
        if (!cat_sp.ptr) {
            fn_sp_dtor(&sub_sp);
            return false;
        }

        // Attach submenu (retain our local ref until children are added!)
        InterlockedIncrement(reinterpret_cast<volatile LONG*>(sub_sp.ctrl + 0x08));
        BoostSharedPtr sub_copy = sub_sp;
        fn_set_sub(cat_sp.ptr, &sub_copy);

        // Append every Turbo+ Action as a bindable command item
        for (size_t i = 0; i < n; ++i) {
            const uint32_t ev = g_turbo_action_evt_ids[i];
            if (ev == 0u) continue;
            const wchar_t* nm = acts[i].name.empty() ? L"Untitled Turbo+ Action" : acts[i].name.c_str();
            const int32_t  nl = static_cast<int32_t>(std::wcslen(nm));
            alignas(16) uint8_t item_str[64]{};
            fn_str_def(item_str);
            fn_str_utf16(item_str, nm, nl);
            BoostSharedPtr item_sp{ nullptr, nullptr };
            fn_item_create(&item_sp, 0u, item_str, ev);
            fn_str_dtor(item_str);
            if (item_sp.ptr) {
                // PWMenu::AddItem takes by-value shared_ptr (consumes item_sp's ref cleanly!)
                fn_add_item(sub_sp.ptr, &item_sp);
            }
        }

        fn_sp_dtor(&sub_sp);
        // Transfer cat_sp ownership into the Auto Actions root menu!
        fn_add_item(root_menu_ptr, &cat_sp);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static BoostSharedPtr* __fastcall detour_get_auto_action_menu(void* mgr, BoostSharedPtr* out_menu_sp) {
    BoostSharedPtr* ret = g_orig_get_auto_action_menu(mgr, out_menu_sp);
    if (ret && ret->ptr && g_live_enabled.load(std::memory_order_relaxed)) {
        const auto acts = g_expanded_actions.get_actions();
        if (!acts.empty()) {
            append_turbo_actions_to_auto_action_menu_seh(ret->ptr, acts);
        }
    }
    return ret;
}

static HWND resolve_csp_owner_hwnd() noexcept;

static bool is_csp_modal_dialog_blocking_shortcuts(uint32_t flags) noexcept {
    const HWND main_hw = resolve_csp_owner_hwnd();
    if (main_hw && IsWindow(main_hw) && !IsWindowEnabled(main_hw)) {
        // A Win32 modal dialog (e.g. Shortcut Settings, Preferences, Save As, New Canvas)
        // has disabled the main CSP frame — never steal keys or execute global actions!
        return true;
    }
    if (flags != 0u) {
        const HWND fg = GetFocus();
        if (fg && IsWindow(fg)) {
            wchar_t cls[64]{};
            if (GetClassNameW(fg, cls, 64) > 0) {
                if (_wcsicmp(cls, L"Edit") == 0 ||
                    _wcsnicmp(cls, L"RichEdit", 8) == 0 ||
                    _wcsnicmp(cls, L"RICHEDIT", 8) == 0 ||
                    _wcsicmp(cls, L"ComboBox") == 0) {
                    return true;
                }
            }
            const HWND top = GetAncestor(fg, GA_ROOT);
            if (top && top != main_hw && IsWindow(top)) {
                wchar_t tcls[64]{};
                if (GetClassNameW(top, tcls, 64) > 0 && _wcsicmp(tcls, L"#32770") == 0) {
                    return true;
                }
            }
        }
    }
    return false;
}

// Replicates CSP 5.2.1.0 Cmd::Inner (0x141A5F870) exact modal/dialog/shortcut-capture propagation gates:
//   1) 0x141A2DB70 (active capture / popup guard)
//   2) 0x141A9EA00 ([0x145F82918] != 0 global command suppression)
//   3) Walk PWCommandTarget chain via [cur + 0x18] calling 0x141A5FC40(cur, evt_id, flags) at every non-root node
//      so modal dialogs (Shortcut Settings, Preferences, text widgets) stop global Turbo+ Action execution cleanly!
static bool can_cmd_reach_app_root_seh(void* cmd_mgr, uint32_t evt_id, uint32_t flags) noexcept {
    if (!cmd_mgr) return false;
    using GuardFn     = int32_t(__fastcall*)();
    using PropagateFn = int32_t(__fastcall*)(void* target, uint32_t evt_id, uint32_t flags);
    auto fn_guard1   = g_sym_table.helper_fn<GuardFn>("Cmd::GuardPopupCapture");
    auto fn_guard2   = g_sym_table.helper_fn<GuardFn>("Cmd::GuardGlobalLock");
    auto fn_can_prop = g_sym_table.helper_fn<PropagateFn>("Cmd::TargetCanPropagate");
    __try {
        if (fn_guard1 && fn_guard1() != 0) return false;
        if (fn_guard2 && fn_guard2() != 0) return false;
        uint8_t* cur = reinterpret_cast<uint8_t*>(cmd_mgr);
        for (int depth = 0; depth < 64 && cur; ++depth) {
            uint8_t* next = *reinterpret_cast<uint8_t**>(cur + 0x18);
            if (!next) {
                return true; // Reached root application target without hitting any modal/dialog barrier!
            }
            if (fn_can_prop && fn_can_prop(cur, evt_id, flags) == 0) {
                return false; // Blocked by modal dialog (Shortcut Settings, Preferences, text box, etc.)!
            }
            cur = next;
        }
        return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static int32_t __fastcall detour_cmd_inner(void* cmd_mgr, uint32_t evt_id, uint32_t sub_id, uint32_t flags) {
    const bool exp_act_live = g_live_enabled.load(std::memory_order_relaxed) && g_cfg_ext.feature_expanded_actions;
    if (exp_act_live && evt_id != 0u && g_turbo_action_evts_ready.load(std::memory_order_acquire)) {
        for (size_t i = 0; i < kMaxTurboShortcutActions; ++i) {
            if (g_turbo_action_evt_ids[i] == evt_id) {
                // Never execute a global Turbo+ Action when a modal dialog (like Shortcut Settings!),
                // popup capture, or text input control blocks propagation to the app root!
                if (is_csp_modal_dialog_blocking_shortcuts(flags) ||
                    !can_cmd_reach_app_root_seh(cmd_mgr, evt_id, flags)) {
                    return g_orig_cmd_inner(cmd_mgr, evt_id, sub_id, flags);
                }
                g_expanded_actions.on_csp_shortcut_action(i);
                return 1;
            }
        }
    }
    const int32_t rc = g_orig_cmd_inner(cmd_mgr, evt_id, sub_id, flags);
    if (rc != 0 && evt_id != 0u) {
        g_guide_layer_cache.bump_epoch();
        if (exp_act_live && g_expanded_actions.is_recording_fast()) {
            g_expanded_actions.on_csp_command_event(evt_id);
        }
    }
    return rc;
}

static bool get_live_active_canvas_model_sp_seh(BoostSharedPtr* out_cm_sp) noexcept {
    if (!out_cm_sp) return false;
    out_cm_sp->ptr  = nullptr;
    out_cm_sp->ctrl = nullptr;
    using GetActiveCmFn = BoostSharedPtr*(__fastcall*)(void* ur_app, BoostSharedPtr* out_sp);
    auto fn_get_cm = g_sym_table.helper_fn<GetActiveCmFn>("URApp::GetActiveCanvasModel");
    auto** app_ctx_slot = g_sym_table.global_ptr<void*>("PWAppContextPtr");
    if (!fn_get_cm || !app_ctx_slot) return false;
    __try {
        void* app_ctx = *app_ctx_slot;
        if (!app_ctx) return false;
        void* ur_app = *reinterpret_cast<void* const*>(app_ctx);
        if (!ur_app) return false;
        fn_get_cm(ur_app, out_cm_sp);
        if (out_cm_sp->ptr) {
            g_last_canvas_model.store(out_cm_sp->ptr, std::memory_order_release);
            return true;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out_cm_sp->ptr  = nullptr;
        out_cm_sp->ctrl = nullptr;
    }
    return false;
}

static bool get_active_doc_root_sp_seh(void** out_root_ptr, void** out_root_ctrl) noexcept {
    if (!out_root_ptr || !out_root_ctrl) return false;
    *out_root_ptr  = nullptr;
    *out_root_ctrl = nullptr;
    using SpDtorFn = void(__fastcall*)(BoostSharedPtr* sp);
    auto fn_sp_dtor = g_sym_table.helper_fn<SpDtorFn>("SharedPtr::Dtor");

    BoostSharedPtr cm_sp{ nullptr, nullptr };
    const bool have_cm_sp = get_live_active_canvas_model_sp_seh(&cm_sp);
    void* cm = have_cm_sp ? cm_sp.ptr : g_last_canvas_model.load(std::memory_order_acquire);
    bool ok = false;
    __try {
        void* lm = nullptr;
        if (cm) {
            // Verified against PWCanvasModel::GetCurrentLayer (0x2A82BC0):
            // cm+0x100 -> doc, doc+0xA0 -> doc_data, doc_data+0x88 -> PWLayerManager*, lm+0x08/+0x10 -> root PWLayer sp
            void* doc = *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(cm) + 0x100);
            if (doc) {
                void* doc_data = *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(doc) + 0xA0);
                if (doc_data) {
                    lm = *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(doc_data) + 0x88);
                    if (lm) g_last_layer_mgr.store(lm, std::memory_order_release);
                }
            }
        }
        if (!lm) lm = g_last_layer_mgr.load(std::memory_order_acquire);
        if (lm) {
            void* root_ptr  = *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(lm) + 0x08);
            void* root_ctrl = *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(lm) + 0x10);
            if (root_ptr && root_ctrl &&
                *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(root_ctrl) + 0x08) > 0) {
                *out_root_ptr  = root_ptr;
                *out_root_ctrl = root_ctrl;
                ok = true;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    if (have_cm_sp && cm_sp.ctrl && fn_sp_dtor) {
        __try { fn_sp_dtor(&cm_sp); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }
    return ok;
}

// ============================================================================
// Experimental (General): Dim the Layer palette eye icon on layers with no canvas data.
// Hooks URLayerListView::Draw (0xAD6200). Before CSP paints, every full-strength eye (state 0x11)
// whose PWLayer holds no pixels is switched to CSP's own dimmed state (0x01, the "parent hidden"
// look) and restored right after Draw returns, so the dim is drawn by CSP itself (native tint,
// theme-correct icon variant, DPI scaling). Off / Stock Mode = pure pass-through.
// ============================================================================
static inline bool empty_eye_live_on() noexcept {
    return g_live_enabled.load(std::memory_order_relaxed) && g_cfg.enabled && g_cfg_ext.exp_dim_empty_layer_eye;
}

static inline bool empty_eye_on_ui_thread() noexcept {
    const DWORD ui = g_ui_tid.load(std::memory_order_relaxed);
    return ui == 0 || ui == GetCurrentThreadId();
}

static void empty_eye_bind_once() noexcept {
    if (g_empty_eye_bound) return;
    EmptyLayerEyeEngine::Bindings b{};
    b.te_lock_read     = g_sym_table.helper_fn<EmptyLayerEyeEngine::TeLockReadFn>("TileEntry::LockRead");
    b.te_unlock_read   = g_sym_table.helper_fn<EmptyLayerEyeEngine::TeUnlockReadFn>("TileEntry::UnlockRead");
    b.has_prop         = g_sym_table.helper_fn<EmptyLayerEyeEngine::HasPropFn>("PWLayer::HasProp");
    b.get_prop_ptr     = g_sym_table.helper_fn<EmptyLayerEyeEngine::GetPropPtrFn>("PWLayer::GetPropPtr");
    b.off_folder_flags = g_csp_structs.pwlayer_folder_flags;
    b.off_children_beg = g_csp_structs.pwlayer_children_beg;
    b.off_children_end = g_csp_structs.pwlayer_children_end;
    g_empty_eye.bind(b);
    g_empty_eye_bound = true;
}

// Changes on every tile write, stroke, erase, clear, fill, layer switch, and undo/redo,
// independent of g_gpu_canvas_write_dirty (Issue #102).
static uint64_t empty_eye_epoch() noexcept {
    const uint64_t a = g_canvas_content_gen.load(std::memory_order_acquire);
    const uint64_t b = g_gpu_scene_gen.load(std::memory_order_acquire);
    const uint64_t c = g_empty_eye_content_seq.load(std::memory_order_acquire);
    return (a * 0x9E3779B97F4A7C15ULL) ^ (b * 0xBF58476D1CE4E5B9ULL) ^ (c * 0x94D049BB133111EBULL) ^ (c >> 11);
}

static bool empty_eye_is_layer_list_view_seh(void* view) noexcept {
    void** vt = g_sym_table.vtable_ptr("URLayerListView");
    if (!view || !vt) return false;
    __try {
        return *reinterpret_cast<void** const*>(view) == vt;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Issue #102: 0x19EE0C0 was PWView::Update() (no-op without a dirty rect). Real PWView::Invalidate
// is 0x19F5F40 (calls root_view->vtable[+0x2A8] -> PWWindow::InvalidateWindowRect -> InvalidateRect).
// Fall back to GetRootView/GetLocalRect/ConvertToWindow/vtable[+0x2A8] if an older map has 0x19EE0C0.
static bool empty_eye_invalidate_via_root_seh(void* view) noexcept {
    using GetRootFn  = BoostSharedPtr*(__fastcall*)(void* v, BoostSharedPtr* out_sp);
    using LocRectFn  = int32_t*(__fastcall*)(void* v, int32_t* out_rc);
    using ConvWinFn  = int32_t*(__fastcall*)(void* v, int32_t* out_win, const int32_t* in_loc);
    using RootInvFn  = void(__fastcall*)(void* root_view, const int32_t* win_rc);
    using SpDtorFn   = void(__fastcall*)(BoostSharedPtr* sp);
    auto fn_root = g_sym_table.helper_fn<GetRootFn>("PWView::GetRootView");
    auto fn_loc  = g_sym_table.helper_fn<LocRectFn>("PWView::GetLocalRect");
    auto fn_conv = g_sym_table.helper_fn<ConvWinFn>("PWView::ConvertToWindow");
    auto fn_dtor = g_sym_table.helper_fn<SpDtorFn>("SharedPtr::Dtor");
    if (!fn_root || !fn_loc || !fn_conv || !fn_dtor || !view) return false;
    BoostSharedPtr root_sp{ nullptr, nullptr };
    bool ok = false;
    __try {
        int32_t loc_rc[4]{};
        fn_loc(view, loc_rc);
        if (loc_rc[2] > loc_rc[0] && loc_rc[3] > loc_rc[1]) {
            fn_root(view, &root_sp);
            if (root_sp.ptr) {
                int32_t win_rc[4]{};
                fn_conv(view, win_rc, loc_rc);
                auto** vtbl = *reinterpret_cast<void***>(root_sp.ptr);
                if (vtbl && vtbl[0x2A8u / 8u]) {
                    auto fn_inv = reinterpret_cast<RootInvFn>(vtbl[0x2A8u / 8u]);
                    fn_inv(root_sp.ptr, win_rc);
                    ok = true;
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    if (root_sp.ctrl) {
        __try { fn_dtor(&root_sp); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }
    return ok;
}

static void empty_eye_invalidate_view(void* view) noexcept {
    if (!view) return;
    using ViewInvalidateFn = void(__fastcall*)(void* view);
    const uint64_t inv_rva = g_sym_table.helper_rva("PWView::Invalidate");
    auto fn = (inv_rva != 0ULL && inv_rva != 0x19EE0C0ULL)
        ? g_sym_table.helper_fn<ViewInvalidateFn>("PWView::Invalidate")
        : nullptr;
    if (fn) {
        __try {
            fn(view);
            ++g_empty_eye.stats().invalidates;
            return;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            ++g_empty_eye.stats().faults;
            return;
        }
    }
    if (empty_eye_invalidate_via_root_seh(view)) {
        ++g_empty_eye.stats().invalidates;
    } else {
        ++g_empty_eye.stats().faults;
    }
}

static bool empty_eye_prepare_key_map() noexcept {
    void* root = nullptr;
    void* root_ctrl = nullptr;
    if (!get_active_doc_root_sp_seh(&root, &root_ctrl) || !root) return false;
    return g_empty_eye_view.rebuild_key_map(static_cast<const uint8_t*>(root), g_empty_eye.bindings());
}

// Thread-safe: posts a coalesced deferred recheck to this generation's own HWND_MESSAGE.
static void empty_eye_post_recheck() noexcept {
    if (!g_empty_eye_last_view.load(std::memory_order_acquire)) return;
    (void)g_empty_eye_msg.post();
}

// UI thread, from our per-generation message window: re-evaluate the palette and repaint it when
// an empty <-> non-empty verdict flipped, a clipped thumbnail paint consumed a flip, or work deferred.
static void empty_eye_run_recheck() noexcept {
    const bool force_inv = g_empty_eye_force_repaint.exchange(false, std::memory_order_acq_rel);
    void* view = g_empty_eye_last_view.load(std::memory_order_acquire);
    if (!view || !empty_eye_live_on() || g_empty_eye_draw_depth > 0) return;
    if (!empty_eye_is_layer_list_view_seh(view)) {
        g_empty_eye_last_view.store(nullptr, std::memory_order_release);
        return;
    }
    empty_eye_bind_once();
    if (!empty_eye_prepare_key_map()) {
        if (force_inv) empty_eye_invalidate_view(view);
        return;
    }
    auto budget = EmptyLayerEyeEngine::make_budget(64u, 0.5);
    const auto pr = g_empty_eye_view.run_pass(static_cast<const uint8_t*>(view), g_empty_eye, empty_eye_epoch(), budget, false);
    if (empty_eye_should_invalidate(force_inv, pr)) {
        empty_eye_invalidate_view(view);
    }
}

// Canvas content or active layer changed: advance epoch and schedule a coalesced UI recheck.
static void empty_eye_on_content_changed() noexcept {
    g_empty_eye_content_seq.fetch_add(1u, std::memory_order_release);
    if (!g_empty_eye_last_view.load(std::memory_order_acquire) || !empty_eye_live_on()) return;
    empty_eye_post_recheck();
}

// Called from TileEntry::UnlockWrite (UI or worker thread) BEFORE releasing [te+0x28].
static void empty_eye_on_tile_write(const void* te, bool brush_down_now) noexcept {
    g_empty_eye.on_tile_unlock_write(te);
    g_empty_eye_content_seq.fetch_add(1u, std::memory_order_release);
    if (!g_empty_eye_last_view.load(std::memory_order_acquire) || !empty_eye_live_on()) return;
    if (!brush_down_now) {
        empty_eye_post_recheck();
        return;
    }
    // First dab of a stroke notifies immediately (brightens an empty layer on first contact).
    if (!g_empty_eye_stroke_notified.exchange(true, std::memory_order_acq_rel)) {
        g_empty_eye_last_drag_post_ms.store(GetTickCount64(), std::memory_order_relaxed);
        empty_eye_post_recheck();
        return;
    }
    // Live drag (e.g. erasing a layer empty): pace rechecks at ~30 Hz (<= 0.04 ms each).
    const uint64_t now  = GetTickCount64();
    uint64_t       prev = g_empty_eye_last_drag_post_ms.load(std::memory_order_relaxed);
    if (now >= prev && (now - prev) >= 33u &&
        g_empty_eye_last_drag_post_ms.compare_exchange_strong(prev, now, std::memory_order_acq_rel)) {
        empty_eye_post_recheck();
    }
}

// Settings / Stock Mode change: drop caches and repaint so the palette instantly returns to stock
// (or picks the feature up again).
static void empty_eye_on_settings_changed() noexcept {
    g_empty_eye.clear_caches();
    g_empty_eye_force_repaint.store(false, std::memory_order_release);
    g_empty_eye_content_seq.fetch_add(1u, std::memory_order_release);
    if (empty_eye_on_ui_thread()) {
        g_empty_eye_msg.ensure_created_on_ui_thread(&empty_eye_run_recheck);
    }
    void* view = g_empty_eye_last_view.load(std::memory_order_acquire);
    if (view && empty_eye_on_ui_thread() && empty_eye_is_layer_list_view_seh(view)) {
        empty_eye_invalidate_view(view);
    }
}

struct EmptyEyeRestoreGuard {
    ~EmptyEyeRestoreGuard() noexcept { g_empty_eye_view.restore(); }
};

static void __fastcall detour_layer_list_draw(void* view, void* gc) {
    // Pure UI paint: CSP's palette offscreen writes must never look like canvas edits.
    ScopedPureUiOverlayOp ui_op;
    if (view && empty_eye_on_ui_thread()) {
        g_empty_eye_last_view.store(view, std::memory_order_release);
        g_empty_eye_msg.ensure_created_on_ui_thread(&empty_eye_run_recheck);
    }
    if (!view || g_empty_eye_draw_depth > 0 || !empty_eye_live_on() || !empty_eye_on_ui_thread()) {
        g_orig_layer_list_draw(view, gc);
        return;
    }
    empty_eye_bind_once();
    ++g_empty_eye.stats().draw_calls;

    LARGE_INTEGER q0{}, q1{}, qf{};
    QueryPerformanceCounter(&q0);
    EmptyLayerEyeView::PassResult pr{};
    if (empty_eye_prepare_key_map()) {
        auto budget = EmptyLayerEyeEngine::make_budget(64u, 0.5);
        pr = g_empty_eye_view.run_pass(static_cast<const uint8_t*>(view), g_empty_eye, empty_eye_epoch(), budget, true);
    }
    QueryPerformanceCounter(&q1);
    QueryPerformanceFrequency(&qf);
    if (qf.QuadPart > 0) {
        const uint64_t us = static_cast<uint64_t>((q1.QuadPart - q0.QuadPart) * 1000000LL / qf.QuadPart);
        auto& st = g_empty_eye.stats();
        st.last_pass_us = us;
        if (us > st.max_pass_us) st.max_pass_us = us;
    }

    ++g_empty_eye_draw_depth;
    {
        EmptyEyeRestoreGuard restore_after_draw;
        g_orig_layer_list_draw(view, gc);
    }
    --g_empty_eye_draw_depth;

    // Issue #102: a flip observed during a clipped thumbnail paint updated layer_cache_ without
    // repainting the eye column; latch force_repaint so empty_eye_run_recheck() invalidates once.
    if (pr.ok && (pr.flips > 0u || pr.deferred)) {
        if (pr.flips > 0u) {
            g_empty_eye_force_repaint.store(true, std::memory_order_release);
        }
        empty_eye_post_recheck();
    }
}

static bool get_active_layer_sp_seh(void** out_layer_ptr, void** out_layer_ctrl) noexcept {
    if (!out_layer_ptr || !out_layer_ctrl) return false;
    *out_layer_ptr  = nullptr;
    *out_layer_ctrl = nullptr;
    using GetCurLayerFn = BoostSharedPtr*(__fastcall*)(void* cm, BoostSharedPtr* out_sp);
    using SpDtorFn      = void(__fastcall*)(BoostSharedPtr* sp);
    auto fn_get_cur = g_sym_table.helper_fn<GetCurLayerFn>("PWCanvasModel::GetCurrentLayer");
    auto fn_sp_dtor = g_sym_table.helper_fn<SpDtorFn>("SharedPtr::Dtor");
    if (!fn_get_cur || !fn_sp_dtor) return false;

    BoostSharedPtr cm_sp{ nullptr, nullptr };
    const bool have_cm_sp = get_live_active_canvas_model_sp_seh(&cm_sp);
    void* cm = have_cm_sp ? cm_sp.ptr : g_last_canvas_model.load(std::memory_order_acquire);
    bool ok = false;
    __try {
        if (cm) {
            // Refresh cached PWLayerManager + read document root so we NEVER mistake root for a user-selected layer
            // (e.g. when a Light Table layer is selected and PWLayerManager::current_layer is nullptr or off-tree!)
            void* doc_root = nullptr;
            void* doc = *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(cm) + 0x100);
            if (doc) {
                void* doc_data = *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(doc) + 0xA0);
                if (doc_data) {
                    void* lm = *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(doc_data) + 0x88);
                    if (lm) {
                        g_last_layer_mgr.store(lm, std::memory_order_release);
                        doc_root = *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(lm) + 0x08);
                    }
                }
            }
            BoostSharedPtr cur_sp{ nullptr, nullptr };
            fn_get_cur(cm, &cur_sp);
            if (cur_sp.ptr && cur_sp.ctrl && cur_sp.ptr != doc_root) {
                // Only report as active regular layer if it actually belongs to the document layer stack!
                void* cur_root = ExpandedAutoActionsEngine::walk_layer_parent_seh(cur_sp.ptr, 32);
                if (!doc_root || cur_root == doc_root) {
                    *out_layer_ptr  = cur_sp.ptr;
                    *out_layer_ctrl = cur_sp.ctrl;
                    ok = true;
                }
            }
            if (cur_sp.ctrl) fn_sp_dtor(&cur_sp);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    if (have_cm_sp && cm_sp.ctrl) {
        __try { fn_sp_dtor(&cm_sp); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }
    return ok;
}

static bool select_layer_in_csp_seh(void* layer_ptr, void* layer_ctrl) noexcept {
    if (!layer_ptr || !layer_ctrl) return false;
    using GetCurLayerFn = BoostSharedPtr*(__fastcall*)(void* cm, BoostSharedPtr* out_sp);
    using SpDtorFn      = void(__fastcall*)(BoostSharedPtr* sp);
    auto fn_get_cur = g_sym_table.helper_fn<GetCurLayerFn>("PWCanvasModel::GetCurrentLayer");
    auto fn_sp_dtor = g_sym_table.helper_fn<SpDtorFn>("SharedPtr::Dtor");

    BoostSharedPtr cm_sp{ nullptr, nullptr };
    const bool have_cm_sp = get_live_active_canvas_model_sp_seh(&cm_sp);
    bool ok = false;
    __try {
        // Verify the boost::shared_ptr control block still has live strong refs!
        volatile LONG* use_cnt = reinterpret_cast<volatile LONG*>(reinterpret_cast<uint8_t*>(layer_ctrl) + 0x08);
        if (*use_cnt <= 0) goto cleanup;

        void* target_root = ExpandedAutoActionsEngine::walk_layer_parent_seh(layer_ptr, 32);
        void* cm = have_cm_sp ? cm_sp.ptr : g_last_canvas_model.load(std::memory_order_acquire);

        // Verify cm belongs to the same document root as target_root (prevents cross-document corruption)
        bool cm_matches = true;
        if (cm) {
            void* cm_root = nullptr;
            void* doc = *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(cm) + 0x100);
            if (doc) {
                void* doc_data = *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(doc) + 0xA0);
                if (doc_data) {
                    void* lm_live = *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(doc_data) + 0x88);
                    if (lm_live) {
                        g_last_layer_mgr.store(lm_live, std::memory_order_release);
                        cm_root = *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(lm_live) + 0x08);
                    }
                }
            }
            if (cm_root) {
                cm_matches = (cm_root == target_root);
            } else if (fn_get_cur && fn_sp_dtor) {
                BoostSharedPtr cur_sp{ nullptr, nullptr };
                fn_get_cur(cm, &cur_sp);
                if (cur_sp.ptr) {
                    void* cur_root = ExpandedAutoActionsEngine::walk_layer_parent_seh(cur_sp.ptr, 32);
                    cm_matches = (cur_root == target_root);
                }
                if (cur_sp.ctrl) fn_sp_dtor(&cur_sp);
            }
        }

        // Primary path: PWCanvasModel::SetCurrentLayer (0x2AB7E30) — updates PWLayerManager,
        // Layer Palette UI highlight, Canvas, Timeline, and broadcasts official PWEvents!
        if (cm && g_orig_canvas_setcur_layer && cm_matches) {
            InterlockedIncrement(use_cnt);
            BoostSharedPtr sp_copy{ layer_ptr, reinterpret_cast<uint8_t*>(layer_ctrl) };
            g_orig_canvas_setcur_layer(cm, &sp_copy, 1, 0);
            ok = true;
            goto cleanup;
        }

        // Fallback path: PWLayerManager::SetCurrentLayer (if canvas model wasn't available)
        void* lm = g_last_layer_mgr.load(std::memory_order_acquire);
        const bool lm_matches = (lm != nullptr) &&
            (*reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(lm) + 0x08) == target_root);
        if (lm && g_orig_layer_mgr_cur && lm_matches) {
            InterlockedIncrement(use_cnt);
            BoostSharedPtr sp_copy{ layer_ptr, reinterpret_cast<uint8_t*>(layer_ctrl) };
            uint32_t changed = 0;
            g_orig_layer_mgr_cur(lm, &sp_copy, 1u, &changed);
            ok = true;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
cleanup:
    if (have_cm_sp && cm_sp.ctrl && fn_sp_dtor) {
        __try { fn_sp_dtor(&cm_sp); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }
    return ok;
}

static void __fastcall detour_canvas_set_cur_layer(
    void* canvas_model, BoostSharedPtr* layer_byval, int32_t clear_others, int32_t skip_flag
) {
    g_guide_layer_cache.bump_epoch();
    g_tl_scroll_cache.bump_epoch();
    g_gpu_scene_gen.fetch_add(1, std::memory_order_release);
    g_canvas_content_gen.fetch_add(1, std::memory_order_release);
    if (canvas_model) g_last_canvas_model.store(canvas_model, std::memory_order_release);
    void* const sel_layer_ptr = (layer_byval && layer_byval->ptr) ? layer_byval->ptr : nullptr;
    if (sel_layer_ptr) {
        g_comp_cache.set_active_layer_ancestors(sel_layer_ptr);
        g_playback_scrub.on_current_layer_changed(sel_layer_ptr);
        const DWORD utid = g_ui_tid.load(std::memory_order_relaxed);
        const bool live = g_live_enabled.load(std::memory_order_relaxed);
        const bool use_exp = live && g_cfg_ext.feature_expanded_actions;
        g_expanded_actions.on_layer_selected_event(layer_byval, utid, use_exp);
        g_file_history.on_layer_tree_hint(sel_layer_ptr, utid);
    }
    g_orig_canvas_setcur_layer(canvas_model, layer_byval, clear_others, skip_flag);
    empty_eye_on_content_changed();
    if (sel_layer_ptr) {
        g_layer_select_popup.note_owner_hwnd(resolve_csp_owner_hwnd());
        g_layer_select_popup.on_layer_selected(
            sel_layer_ptr,
            g_ui_tid.load(std::memory_order_relaxed),
            g_cfg_ext.exp_layer_select_popup,
            g_live_enabled.load(std::memory_order_relaxed),
            layer_popup_util::make_popup_config(
                g_cfg_ext.layer_select_popup_pos,
                g_cfg_ext.layer_select_popup_cursor_side,
                g_cfg_ext.layer_select_popup_fade_speed
            )
        );
    }
    if (clear_others != 0 &&
        g_live_enabled.load(std::memory_order_relaxed) &&
        g_cfg_ext.exp_timeline_layer_sel_parity &&
        g_expanded_actions.is_timeline_parity_reconciling()) {
        g_expanded_actions.schedule_timeline_parity_sync(true, false);
    }
}

static void __fastcall detour_layer_mgr_set_cur(
    void* lm, BoostSharedPtr* layer_byval, uint32_t clear_others, uint32_t* out_changed
) {
    if (g_smart_fill.has_active_session()) {
        g_smart_fill.commit_and_clear_session(true);
    }
    g_guide_layer_cache.bump_epoch();
    g_tl_scroll_cache.bump_epoch();
    g_gpu_scene_gen.fetch_add(1, std::memory_order_release);
    g_canvas_content_gen.fetch_add(1, std::memory_order_release);
    if (lm) g_last_layer_mgr.store(lm, std::memory_order_release);
    void* const sel_layer_ptr = (layer_byval && layer_byval->ptr) ? layer_byval->ptr : nullptr;
    if (sel_layer_ptr) {
        g_comp_cache.set_active_layer_ancestors(sel_layer_ptr);
        g_playback_scrub.on_current_layer_changed(sel_layer_ptr);
        const DWORD utid = g_ui_tid.load(std::memory_order_relaxed);
        const bool live = g_live_enabled.load(std::memory_order_relaxed);
        const bool use_exp = live && g_cfg_ext.feature_expanded_actions;
        g_expanded_actions.on_layer_selected_event(layer_byval, utid, use_exp);
        g_file_history.on_layer_tree_hint(sel_layer_ptr, utid);
    }
    g_orig_layer_mgr_cur(lm, layer_byval, clear_others, out_changed);
    empty_eye_on_content_changed();
    if (sel_layer_ptr) {
        g_layer_select_popup.note_owner_hwnd(resolve_csp_owner_hwnd());
        g_layer_select_popup.on_layer_selected(
            sel_layer_ptr,
            g_ui_tid.load(std::memory_order_relaxed),
            g_cfg_ext.exp_layer_select_popup,
            g_live_enabled.load(std::memory_order_relaxed),
            layer_popup_util::make_popup_config(
                g_cfg_ext.layer_select_popup_pos,
                g_cfg_ext.layer_select_popup_cursor_side,
                g_cfg_ext.layer_select_popup_fade_speed
            )
        );
    }
    if (clear_others != 0 &&
        g_live_enabled.load(std::memory_order_relaxed) &&
        g_cfg_ext.exp_timeline_layer_sel_parity &&
        g_expanded_actions.is_timeline_parity_reconciling()) {
        g_expanded_actions.schedule_timeline_parity_sync(true, false);
    }
}

// ============================================================================
// FEATURE 4 DETOURS: Crash-Proof Running File History
// ============================================================================
static int32_t __fastcall detour_db_chunk_open(void* self, const void* pw_path, int32_t mode) {
    bool is_user_write_save = false;
    if (g_live_enabled.load(std::memory_order_relaxed)) {
        is_user_write_save = g_file_history.on_db_chunk_open_pre(self, pw_path, mode, g_cfg_ext.exp_fast_clip_save);
        // Issue #92: on real .clip write-saves (mode == 0) when CSP is near its MemCheck limit,
        // proactively shed Turbo's slab pool and composite cache headroom so CSP reads/writes tiles
        // without thrashing SWP_0 during Ctrl+S!
        if (is_user_write_save && g_mem_pressure.under_pressure()) {
            if (g_slab_pool.cached_bytes() > 0ULL && g_mem_pressure.try_begin_drain()) {
                g_slab_pool.drain();
                g_mem_pressure.note_slab_drain();
                g_stats.slab_pool_bytes.store(g_slab_pool.cached_bytes(), std::memory_order_relaxed);
                g_mem_pressure.end_drain();
            }
            constexpr uint64_t kSaveTrimTarget = 64ULL * 1024ULL * 1024ULL;
            if (g_comp_cache.bytes_used() > kSaveTrimTarget) {
                if (g_comp_cache.trim_to_bytes(kSaveTrimTarget) > 0ULL) {
                    g_mem_pressure.note_comp_trim();
                }
            }
        }
    }
    ++g_in_db_chunk_open;
    const int32_t rc = g_orig_db_chunk_open(self, pw_path, mode);
    --g_in_db_chunk_open;
    return rc;
}

static void __fastcall detour_db_chunk_close(void* self) {
    g_orig_db_chunk_close(self);
    if (g_live_enabled.load(std::memory_order_relaxed)) {
        g_file_history.on_db_chunk_close_post(self);
    }
}

static bool read_undo_delay_state_seh(void* undo_model, int32_t& out_delay_ms, int32_t& out_armed) noexcept {
    if (!undo_model) return false;
    __try {
        const auto* p = reinterpret_cast<const uint8_t*>(undo_model);
        out_delay_ms = *reinterpret_cast<const int32_t*>(p + 0xB8);
        out_armed    = *reinterpret_cast<const int32_t*>(p + 0xBC);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out_delay_ms = 0;
        out_armed    = 0;
        return false;
    }
}

static void __fastcall detour_undo_notify_single(void* self, int32_t op_type, int32_t merged, void* sp_action) {
    g_orig_undo_notify1(self, op_type, merged, sp_action);
    g_gpu_scene_gen.fetch_add(1, std::memory_order_release);
    g_gpu_tile_write_seq.fetch_add(1, std::memory_order_release);
    g_canvas_content_gen.fetch_add(1, std::memory_order_release);
    empty_eye_on_content_changed();
    g_guide_layer_cache.bump_epoch();
    g_tl_scroll_cache.bump_epoch();
    int32_t delay_ms = 0;
    int32_t armed    = 0;
    const bool have_delay = (self != nullptr) && read_undo_delay_state_seh(self, delay_ms, armed);
    const uint64_t raster_win_ms = (have_delay && delay_ms > 1500 && delay_ms <= 60000)
        ? (static_cast<uint64_t>(delay_ms) + 1000ULL)
        : 2500ULL;
    // CSP 5.2.1.0 PWUndoModel::NotifySingle op_type enum (verified via disassembly of all callers):
    //   0 = Clear undo stack (sp_action=null), 1 = Push/Commit new action, 2 = Push/Merge action.
    // PWUndoModel::NotifyBatch op_type enum: 3 = Undo (Ctrl+Z), 4 = Redo (Ctrl+Y).
    const bool is_do_commit = (op_type == 1 || op_type == 2);
    if (is_do_commit) {
        void* cur_layer_px = nullptr;
        void* cur_layer_ctrl = nullptr;
        if (get_active_layer_sp_seh(&cur_layer_px, &cur_layer_ctrl) && cur_layer_px) {
            g_comp_cache.set_active_layer_ancestors(cur_layer_px);
        }
    }
    void* act_px = nullptr;
    if (sp_action) {
        __try {
            act_px = *reinterpret_cast<void* const*>(sp_action);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            act_px = nullptr;
        }
    }
    shift_line_pressure_engine().on_undo_notify_single(self, op_type, merged, act_px);
    const bool in_c   = (t_in_raster_commit_depth > 0);
    const bool rtool  = timeline_3d_state().is_recent_raster_tool_edit(raster_win_ms);
    const bool rbrush = timeline_3d_state().is_active_brush_stroke(raster_win_ms);
    const bool is_pure_layer = is_do_commit && g_comp_cache.is_active_layer_pure_tile_backed_seh();
    const bool is_lt_cmd = is_do_commit && CompositeTileCache::is_light_table_undo_action_seh(act_px);
    const bool pure_raster_edit = CompositeTileCache::classify_single_undo_pure_raster(
        is_do_commit, in_c, rtool, is_pure_layer, is_lt_cmd);
    static std::atomic<int> s_undo_cls_logs{0};
    if (s_undo_cls_logs.fetch_add(1, std::memory_order_relaxed) < 12) {
        FILE* df = nullptr;
        if (_wfopen_s(&df, paths::diag_log_path(), L"a") == 0 && df) {
            std::fprintf(df, "[UNDO-CLASS] single op=%d merged=%d in_c=%d rtool=%d rbrush=%d pure_l=%d lt=%d -> %s act=%p delay=%d\n",
                op_type, merged, in_c ? 1 : 0, rtool ? 1 : 0, rbrush ? 1 : 0, is_pure_layer ? 1 : 0, is_lt_cmd ? 1 : 0,
                pure_raster_edit ? "RASTER" : "FULL", g_comp_cache.active_layer_ptr(), delay_ms);
            std::fclose(df);
        }
    }
    if (op_type == 0) {
        g_pure_raster_undo_set.clear();
    } else if (pure_raster_edit && act_px) {
        g_pure_raster_undo_set.record(act_px);
    }
    if (pure_raster_edit) {
        timeline_3d_state().bump_raster_edit_epoch();
        g_undo_pure_raster_edits.fetch_add(1, std::memory_order_relaxed);
    } else {
        timeline_3d_state().bump_3d_edit_epoch();
        g_undo_full_epoch_bumps.fetch_add(1, std::memory_order_relaxed);
    }
    if (self) {
        g_redo_recovery.note_active_canvas_model(self);
        g_wm_timer_guard.register_undo_timer(reinterpret_cast<uint8_t*>(self) + 0xA0);
        if (have_delay) {
            if (armed == 1 && delay_ms >= 0 && delay_ms <= 60000) {
                g_wm_timer_guard.arm_undo_deadline(rb_now_us(), delay_ms);
            } else if (armed == 0) {
                g_wm_timer_guard.disarm_undo_deadline();
            }
        }
    }
    if (op_type == 1) {
        g_expanded_actions.on_undo_event();
    } else if (op_type == 0 && g_expanded_actions.is_recording_fast()) {
        g_expanded_actions.on_edit_committed_event();
    }
    if (g_live_enabled.load(std::memory_order_relaxed)) {
        g_file_history.on_undo_commit(self, op_type, g_ui_tid.load(std::memory_order_relaxed), !pure_raster_edit);
    }
}

static bool is_undo_batch_all_pure_raster_seh(void* vec_actions, size_t& out_count) noexcept {
    out_count = 0;
    if (!vec_actions) return false;
    __try {
        // Verified at 0x141BEA000: vec_actions + 0x00 = BoostSharedPtr* begin, + 0x08 = end (16B/elem)
        const auto* beg = *reinterpret_cast<const BoostSharedPtr* const*>(vec_actions);
        const auto* end = *reinterpret_cast<const BoostSharedPtr* const*>(reinterpret_cast<const uint8_t*>(vec_actions) + 8);
        if (!beg || end <= beg) return false;
        const ptrdiff_t n = end - beg;
        if (n <= 0 || n > 256) return false;
        out_count = static_cast<size_t>(n);
        for (ptrdiff_t i = 0; i < n; ++i) {
            if (!beg[i].ptr || !g_pure_raster_undo_set.contains(beg[i].ptr)) {
                return false;
            }
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static size_t extract_undo_batch_actions_seh(void* vec_actions, const void** out_ptrs, size_t cap) noexcept {
    if (!vec_actions || !out_ptrs || cap == 0u) return 0u;
    __try {
        const auto* beg = *reinterpret_cast<const BoostSharedPtr* const*>(vec_actions);
        const auto* end = *reinterpret_cast<const BoostSharedPtr* const*>(reinterpret_cast<const uint8_t*>(vec_actions) + 8);
        if (!beg || end <= beg) return 0u;
        const ptrdiff_t n = end - beg;
        if (n <= 0) return 0u;
        const size_t total = static_cast<size_t>(n);
        // Keep the trailing `cap` actions because vec_actions[N-1] is the final command executed.
        const size_t start = (total > cap) ? (total - cap) : 0u;
        const size_t count = total - start;
        for (size_t i = 0; i < count; ++i) {
            out_ptrs[i] = beg[start + i].ptr;
        }
        return count;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0u;
    }
}

static void __fastcall detour_undo_notify_batch(void* self, int32_t op_type, void* vec_actions) {
    g_orig_undo_notifyb(self, op_type, vec_actions);
    if (op_type == 3 || op_type == 4) {
        const void* slp_batch_ptrs[256]{};
        const size_t slp_batch_n = extract_undo_batch_actions_seh(vec_actions, slp_batch_ptrs, 256u);
        shift_line_pressure_engine().on_csp_undo_notify_batch(self, op_type, slp_batch_ptrs, slp_batch_n);
    }
    g_gpu_scene_gen.fetch_add(1, std::memory_order_release);
    g_gpu_tile_write_seq.fetch_add(1, std::memory_order_release);
    g_canvas_content_gen.fetch_add(1, std::memory_order_release);
    empty_eye_on_content_changed();
    g_guide_layer_cache.bump_epoch();
    g_tl_scroll_cache.bump_epoch();
    // NotifyBatch is Undo (op_type=3) or Redo (op_type=4). If every action in the batch was recorded
    // as a pure tile-backed raster edit, hash_offscreen_tiles_rev hashes exact TileBlock* + uniform
    // color so untouched tiles stay 100% valid across Ctrl+Z / Ctrl+Y without wiping Render Preview!
    size_t batch_cnt = 0;
    const bool all_pure_raster =
        (op_type == 3 || op_type == 4) && is_undo_batch_all_pure_raster_seh(vec_actions, batch_cnt);
    static std::atomic<int> s_batch_cls_logs{0};
    if (s_batch_cls_logs.fetch_add(1, std::memory_order_relaxed) < 16) {
        FILE* df = nullptr;
        if (_wfopen_s(&df, paths::diag_log_path(), L"a") == 0 && df) {
            std::fprintf(df, "[UNDO-CLASS] batch op=%d count=%zu all_raster=%d -> %s\n",
                op_type, batch_cnt, all_pure_raster ? 1 : 0, all_pure_raster ? "RASTER" : "FULL");
            std::fclose(df);
        }
    }
    if (all_pure_raster) {
        timeline_3d_state().bump_raster_edit_epoch();
        g_undo_pure_raster_edits.fetch_add(1, std::memory_order_relaxed);
        g_undo_batch_raster_hits.fetch_add(1, std::memory_order_relaxed);
    } else {
        timeline_3d_state().bump_3d_edit_epoch();
        g_undo_full_epoch_bumps.fetch_add(1, std::memory_order_relaxed);
    }
    if (self) g_redo_recovery.note_active_canvas_model(self);
    if (op_type == 1) {
        g_expanded_actions.on_undo_event();
    } else if (op_type == 0 && g_expanded_actions.is_recording_fast()) {
        g_expanded_actions.on_edit_committed_event();
    }
    if (g_live_enabled.load(std::memory_order_relaxed)) {
        g_file_history.on_undo_commit(self, op_type, g_ui_tid.load(std::memory_order_relaxed), !all_pure_raster);
    }
}

// ============================================================================
// FEATURE 9 (v3.5.30, Experimental): Redo Recovery (Bidirectional Undo Tree)
// ============================================================================
static void* __fastcall detour_stack_erase_range(
    void*                stack,
    void*                out_iter,
    PWDoCommandListNode* first,
    PWDoCommandListNode* last
) {
    g_guide_layer_cache.bump_epoch();
    if (g_live_enabled.load(std::memory_order_relaxed) && g_cfg_ext.feature_redo_recovery) {
        g_redo_recovery.on_erase_range_pre(stack, first, last, g_cfg.enabled, g_cfg_ext);
    }
    return g_orig_stack_erase_range(stack, out_iter, first, last);
}

static void __fastcall detour_canvas_model_dtor(void* canvas_model) {
    g_smart_fill.commit_and_clear_session(false);
    g_guide_layer_cache.bump_epoch();
    void* expected = canvas_model;
    g_last_canvas_model.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
    g_redo_recovery.on_canvas_dtor(canvas_model);
    g_temp_loop.on_canvas_model_destroyed(canvas_model);
    shift_line_pressure_engine().on_canvas_model_destroyed(canvas_model);
    g_gpu_playback.on_canvas_model_destroyed(canvas_model, g_d3d11_presenter);
    if (g_p_file_history) g_p_file_history->on_canvas_model_destroyed(canvas_model);
    g_orig_canvas_model_dtor(canvas_model);
}

static void* __fastcall detour_stack_dtor(void* stack, uint32_t flags) {
    g_smart_fill.commit_and_clear_session(false);
    g_redo_recovery.on_stack_dtor(stack);
    return g_orig_stack_dtor(stack, flags);
}

static void on_ui_redo_recover(bool force_picker) {
    if (!g_live_enabled.load(std::memory_order_relaxed) || !g_cfg_ext.feature_redo_recovery) return;
    HWND owner = reinterpret_cast<HWND>(static_cast<uintptr_t>(g_stats.main_hwnd_seen.load(std::memory_order_relaxed)));
    if (force_picker) {
        g_redo_recovery.show_native_palette(owner, &g_cfg_ext);
        return;
    }
    g_redo_recovery.trigger_recovery_on_ui_thread(g_cfg_ext, owner, false);
}

static bool query_live_active_canvas_model_for_redo_seh(void*& out_model) noexcept {
    out_model = nullptr;
    using GetActiveCmFn = BoostSharedPtr*(__fastcall*)(void* ur_app, BoostSharedPtr* out_sp);
    using SpDtorFn      = void(__fastcall*)(BoostSharedPtr* sp);
    auto fn_get_cm      = g_sym_table.helper_fn<GetActiveCmFn>("URApp::GetActiveCanvasModel");
    auto fn_sp_dtor     = g_sym_table.helper_fn<SpDtorFn>("SharedPtr::Dtor");
    auto** app_ctx_slot = g_sym_table.global_ptr<void*>("PWAppContextPtr");
    if (!fn_get_cm || !app_ctx_slot) return false;
    BoostSharedPtr cm_sp{ nullptr, nullptr };
    bool queried = false;
    __try {
        void* app_ctx = *app_ctx_slot;
        if (!app_ctx) return false;
        void* ur_app = *reinterpret_cast<void* const*>(app_ctx);
        if (!ur_app) return false;
        fn_get_cm(ur_app, &cm_sp);
        out_model = cm_sp.ptr;
        if (out_model) {
            g_last_canvas_model.store(out_model, std::memory_order_release);
        }
        queried = true;
        if (fn_sp_dtor && cm_sp.ctrl) {
            fn_sp_dtor(&cm_sp);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out_model = nullptr;
        queried   = false;
    }
    return queried;
}

static void on_ui_redo_status(wchar_t* out_buf, size_t cap) {
    if (!out_buf || cap == 0) return;
    const auto snap = g_redo_recovery.get_active_status();
    if (!snap.has_active_canvas) {
        wcsncpy_s(out_buf, cap, L"No active canvas open", _TRUNCATE);
    } else if (snap.branch_count == 0) {
        wcsncpy_s(out_buf, cap, L"0 branches saved for this canvas", _TRUNCATE);
    } else {
        std::swprintf(out_buf, cap, L"%zu %ls saved for this canvas (%zu %ls)",
                      snap.branch_count, (snap.branch_count == 1 ? L"branch" : L"branches"),
                      snap.total_steps, (snap.total_steps == 1 ? L"step" : L"steps"));
    }
}

static bool query_temp_loop_for_scrub(void* tl, int32_t& out_in, int32_t& out_out, uint32_t& out_scrub_mode) {
    return g_temp_loop.query_active_loop_for_timeline(tl, g_cfg, g_cfg_ext, out_in, out_out, out_scrub_mode);
}

static bool query_timeline_layout_rect_for_scrub(RECT& out_client_rc) {
    return g_temp_loop.get_layout_rect(out_client_rc);
}

static bool toggle_native_play_stop_for_scrub() {
    return g_expanded_actions.trigger_native_play_stop_command();
}

static void on_ui_temp_loop_toggle() {
    if (!g_live_enabled.load(std::memory_order_relaxed)) return;
    g_temp_loop.toggle_temp_loop(g_cfg, g_cfg_ext);
}

static void on_ui_temp_loop_status(wchar_t* out_buf, size_t cap) {
    g_temp_loop.get_status_text(out_buf, cap);
}

static void on_cmdbar_hud_toast(const wchar_t* text, uint64_t duration_ms) noexcept {
    HWND ch = reinterpret_cast<HWND>(g_canvas_last_blit_hwnd.load(std::memory_order_relaxed));
    g_playback_scrub.show_brief_hud_message(text, duration_ms, true, ch, true);
}

static void on_cmdbar_chime(bool /*is_switch*/) noexcept {
    if (g_cfg_ext.tool_sounds_enabled) {
        play_turbo_sound_async(TurboSoundId::TempLoopOn);
    }
}

static void on_ui_cmdbar_open_menu() {
    const auto cfg = current_cmdbar_groups_cfg();
    if (!cfg.enabled) return;
    g_cmdbar_groups.open_dropdown_menu(cfg);
}

static void on_ui_cmdbar_status(wchar_t* out_buf, size_t cap) {
    g_cmdbar_groups.get_status_text(out_buf, cap);
}

static void on_ui_brush_lock_toggle() {
    if (!g_live_enabled.load(std::memory_order_relaxed) || !g_cfg.enabled || !g_cfg_ext.exp_brush_size_lock) return;
    g_brush_size_lock.toggle_active_tool_lock(g_cfg_ext.tool_sounds_enabled);
}

static void on_ui_brush_lock_unlock_all() {
    g_brush_size_lock.unlock_all();
}

static void on_ui_brush_lock_status(wchar_t* out_buf, size_t cap) {
    g_brush_size_lock.get_status_text(out_buf, cap);
}

static void on_ui_exp_actions_studio() {
    if (!g_live_enabled.load(std::memory_order_relaxed)) return;
    g_expanded_actions.open_visual_studio(g_features_panel.panel_hwnd());
}

static void on_ui_exp_actions_my_list() {
    if (!g_live_enabled.load(std::memory_order_relaxed)) return;
    g_expanded_actions.open_my_actions_window(g_features_panel.panel_hwnd());
}

static void on_ui_exp_actions_record() {
    if (!g_live_enabled.load(std::memory_order_relaxed)) return;
    g_expanded_actions.toggle_recording(0);
}

static void on_ui_exp_actions_run() {
    if (!g_live_enabled.load(std::memory_order_relaxed)) return;
    g_expanded_actions.run_action_by_index(0, true);
}

static void on_ui_exp_actions_status(wchar_t* out_buf, size_t cap) {
    g_expanded_actions.query_status_text(out_buf, cap);
}

static void* resolve_live_timeline_ptr_seh() noexcept {
    if (void* tl = g_temp_loop.get_ruler_timeline()) return tl;
    if (void* tl = g_playback_scrub.get_active_timeline()) return tl;
    void* cm = g_last_canvas_model.load(std::memory_order_acquire);
    if (!cm) return nullptr;
    __try {
        // Verified 5.2.1.0 chain: PWCanvasModel + 0x1B8 (PWTimeLineController) -> +0x58 (PWTimeLineMgr) -> +0xB0 (PWTimeLine*)
        const auto* ctrl = *reinterpret_cast<const uint8_t* const*>(reinterpret_cast<const uint8_t*>(cm) + 0x1B8);
        if (!ctrl) return nullptr;
        const auto* mgr = *reinterpret_cast<const uint8_t* const*>(ctrl + 0x58);
        if (!mgr) return nullptr;
        void* tl = *reinterpret_cast<void* const*>(mgr + 0xB0);
        return tl;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

static void seed_live_canvas_model_for_redo_seh() noexcept {
    BoostSharedPtr cm_sp{ nullptr, nullptr };
    if (get_live_active_canvas_model_sp_seh(&cm_sp) && cm_sp.ptr) {
        g_redo_recovery.note_active_canvas_model(cm_sp.ptr);
        using SpDtorFn = void(__fastcall*)(BoostSharedPtr*);
        if (auto fn_dtor = g_sym_table.helper_fn<SpDtorFn>("SharedPtr::Dtor"); fn_dtor && cm_sp.ctrl) {
            __try { fn_dtor(&cm_sp); } __except (EXCEPTION_EXECUTE_HANDLER) {}
        }
    }
    void* cur_layer_px = nullptr;
    void* cur_layer_ctrl = nullptr;
    if (get_active_layer_sp_seh(&cur_layer_px, &cur_layer_ctrl) && cur_layer_px) {
        g_comp_cache.set_active_layer_ancestors(cur_layer_px);
    }
}

static TurboCustomActionCallbacks make_expanded_action_custom_cbs() noexcept {
    TurboCustomActionCallbacks cbs{};
    cbs.redo_recovery_fn = [](int mode, const wchar_t* label) -> bool {
        if (!g_live_enabled.load(std::memory_order_relaxed)) return false;
        // Seed active canvas model so recovery works even immediately after hot-reload!
        seed_live_canvas_model_for_redo_seh();
        HWND owner = reinterpret_cast<HWND>(static_cast<uintptr_t>(g_stats.main_hwnd_seen.load(std::memory_order_relaxed)));
        if (mode == 2) {
            if (g_redo_recovery.bookmark_current_redo_tail_on_ui_thread(g_cfg_ext, label)) {
                return true;
            }
            return g_file_history.create_named_checkpoint((label && label[0]) ? label : L"Redo Bookmark");
        }
        if (!g_cfg_ext.feature_redo_recovery) return false;
        if (mode == 1) {
            g_redo_recovery.show_native_palette(owner, &g_cfg_ext);
            return true;
        }
        return g_redo_recovery.trigger_recovery_on_ui_thread(g_cfg_ext, owner, false);
    };
    cbs.history_checkpoint_fn = [](const wchar_t* label) -> bool {
        if (!g_live_enabled.load(std::memory_order_relaxed)) return false;
        return g_file_history.create_named_checkpoint(label);
    };
    cbs.temp_loop_fn = [](int mode, int radius_frames) -> bool {
        if (!g_live_enabled.load(std::memory_order_relaxed)) return false;
        return g_temp_loop.apply_action_mode(mode, radius_frames, g_cfg, g_cfg_ext);
    };
    cbs.fast_paste_or_fill_fn = [](int mode) -> bool {
        if (!g_live_enabled.load(std::memory_order_relaxed)) return false;
        const bool ok = g_expanded_actions.run_csp_menu_command(mode == 1 ? L"Fill" : L"Paste");
        if (ok) {
            g_comp_cache.clear();
            timeline_3d_state().bump_3d_edit_epoch();
        }
        return ok;
    };
    cbs.select_layer_sp_fn = [](void* layer_ptr, void* layer_ctrl) -> bool {
        return select_layer_in_csp_seh(layer_ptr, layer_ctrl);
    };
    cbs.get_active_layer_sp_fn = [](void** out_ptr, void** out_ctrl) -> bool {
        return get_active_layer_sp_seh(out_ptr, out_ctrl);
    };
    cbs.get_active_doc_root_sp_fn = [](void** out_ptr, void** out_ctrl) -> bool {
        return get_active_doc_root_sp_seh(out_ptr, out_ctrl);
    };
    cbs.is_temp_loop_active_fn = []() -> bool {
        return g_temp_loop.is_loop_active(g_cfg, g_cfg_ext);
    };
    cbs.invalidate_render_caches_fn = []() {
        g_comp_cache.clear();
        timeline_3d_state().bump_3d_edit_epoch();
    };
    return cbs;
}

static void trigger_canvas_render_refresh() {
    // 1. Flush EVERY CSP-Turbo render cache instantaneously
    g_comp_cache.clear();
    g_render3d_cache.clear();
    timeline_3d_state().bump_3d_edit_epoch();
    g_ui_cache.release_all();
    g_inv_coalescer.bump_paint_epoch();

    // 1b. Invalidate all live tracked 3D layer PWOffscreen tiles (TileEntry::Invalidate @ 0x14343DC50)
    //     so any stuck/gray cached 3D offscreen immediately re-renders cleanly without reopening .clip!
    const uint32_t inv_3d = g_render3d_cache.invalidate_tracked_3d_offscreens(
        reinterpret_cast<uint8_t*>(g_exe_base)
    );

    // 2. Notify active canvas model (forces CSP to re-composite dirty layers) and nudge viewport redraw (0% zoom drift!)
    const bool did_model = g_redo_recovery.force_notify_active_model();
    const bool did_nudge = g_smooth_viewport.nudge_force_redraw(g_orig_canvas_set_zoom);

    // 3. Also re-invalidate the canvas and main window immediately
    HWND ch = g_playback_scrub.get_canvas_hwnd();
    if (ch && IsWindow(ch)) {
        InvalidateRect(ch, nullptr, FALSE);
        RedrawWindow(ch, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW | RDW_ALLCHILDREN);
    }
    HWND main_h = reinterpret_cast<HWND>(static_cast<uintptr_t>(g_stats.main_hwnd_seen.load(std::memory_order_relaxed)));
    if (main_h && IsWindow(main_h) && main_h != ch) {
        InvalidateRect(main_h, nullptr, FALSE);
    }
    const wchar_t* msg = (inv_3d > 0)
        ? L"Canvas Render Refreshed \x2014 3D & tile caches invalidated & recomposited"
        : ((did_nudge || did_model)
            ? L"Canvas Render Refreshed \x2014 Caches cleared & canvas recomposited"
            : L"Canvas Render Refreshed \x2014 Turbo caches cleared");
    g_playback_scrub.show_brief_hud_message(msg, 1600ULL);
    play_turbo_sound(TurboSoundId::Refresh);
}

static bool match_configured_hotkey_msg(const MSG* msg, const wchar_t* hk_str) noexcept {
    if (!msg || !hk_str || !hk_str[0]) return false;
    if (msg->message != WM_KEYDOWN && msg->message != WM_SYSKEYDOWN) return false;
    if ((msg->lParam & (1LL << 30)) != 0) return false; // ignore key auto-repeat
    const ParsedRedoHotkey hk = parse_redo_hotkey(hk_str);
    if (static_cast<uint32_t>(msg->wParam) != hk.vk) return false;
    const bool ctrl  = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
    const bool shift = (GetKeyState(VK_SHIFT)   & 0x8000) != 0;
    const bool alt   = (GetKeyState(VK_MENU)    & 0x8000) != 0;
    return ctrl == hk.ctrl && shift == hk.shift && alt == hk.alt;
}

static void __fastcall detour_autorec_on_timer(void* self, void* evt) {
    if (g_live_enabled.load(std::memory_order_relaxed) && g_file_history.should_suppress_stock_autorecovery()) {
        return;
    }
    g_orig_autorec_timer(self, evt);
}

// Lightweight live ring tracer for tool switches + keydown/keyup timing (csp_tool_switch_trace.log)
struct ToolSwitchTraceEvent {
    uint64_t tick_ms     = 0;
    uint8_t  kind        = 0; // 1=KEYDN, 2=KEYUP, 3=SELECT_SUBTOOL
    uint8_t  is_rep      = 0;
    uint8_t  mods        = 0; // bit0=Ctrl, bit1=Shift, bit2=Alt, bit3=Space
    uint8_t  tm_1a0      = 0;
    uint32_t vk          = 0;
    int32_t  age_ms      = 0;
    uint32_t held_ms     = 0;
    int32_t  rc          = 0;
    int32_t  tm_120      = 0;
    int32_t  tm_148      = 0;
    int32_t  tm_14c      = 0;
    uint64_t rva[5]{};
    char     from_tool[64]{};
    char     to_tool[64]{};
};

struct ToolSwitchTraceRing {
    static constexpr uint32_t kCap = 128u;
    mutable SRWLOCK      lock  = SRWLOCK_INIT;
    ToolSwitchTraceEvent evs[kCap]{};
    uint32_t             head  = 0u;
    uint32_t             count = 0u;
    uint64_t             vk_down_ms[256]{};
    std::atomic<bool>    dirty{false};

    static void wstr_to_utf8(const std::wstring& s, char* dst, size_t dst_cap) noexcept {
        if (!dst || dst_cap == 0) return;
        dst[0] = '\0';
        if (s.empty()) return;
        int n = WideCharToMultiByte(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()),
                                    dst, static_cast<int>(dst_cap - 1), nullptr, nullptr);
        if (n < 0) n = 0;
        dst[n] = '\0';
    }

    static uint8_t cur_mods() noexcept {
        uint8_t m = 0u;
        if (GetKeyState(VK_CONTROL) & 0x8000) m |= 1u;
        if (GetKeyState(VK_SHIFT)   & 0x8000) m |= 2u;
        if (GetKeyState(VK_MENU)    & 0x8000) m |= 4u;
        if (GetKeyState(VK_SPACE)   & 0x8000) m |= 8u;
        return m;
    }

    void record_key(const MSG* msg) noexcept {
        if (!msg) return;
        const UINT m = msg->message;
        const bool is_dn = (m == WM_KEYDOWN || m == WM_SYSKEYDOWN);
        const bool is_up = (m == WM_KEYUP   || m == WM_SYSKEYUP);
        if (!is_dn && !is_up) return;
        const uint32_t vk = static_cast<uint32_t>(msg->wParam & 0xFFu);
        const bool is_rep = is_dn && ((msg->lParam & (1LL << 30)) != 0);
        if (is_rep) return; // Keep ring focused on actual down/up transitions
        const uint64_t now = GetTickCount64();
        uint32_t held = 0u;
        if (is_dn) {
            vk_down_ms[vk] = now;
        } else if (vk_down_ms[vk] != 0ULL) {
            held = static_cast<uint32_t>(now - vk_down_ms[vk]);
            vk_down_ms[vk] = 0ULL;
        }
        ToolSwitchTraceEvent e{};
        e.tick_ms = now;
        e.kind    = is_dn ? 1u : 2u;
        e.is_rep  = is_rep ? 1u : 0u;
        e.mods    = cur_mods();
        e.vk      = vk;
        e.age_ms  = static_cast<int32_t>(GetTickCount() - static_cast<DWORD>(msg->time));
        e.held_ms = held;
        AcquireSRWLockExclusive(&lock);
        evs[head] = e;
        head = (head + 1u) % kCap;
        if (count < kCap) ++count;
        ReleaseSRWLockExclusive(&lock);
        dirty.store(true, std::memory_order_release);
    }

    void record_select_subtool(
        void*               tool_mgr,
        const std::wstring& from_name,
        const std::wstring& to_name,
        int32_t             rc
    ) noexcept {
        ToolSwitchTraceEvent e{};
        e.tick_ms = GetTickCount64();
        e.kind    = 3u;
        e.mods    = cur_mods();
        e.rc      = rc;
        if (tool_mgr) {
            __try {
                const auto* p = reinterpret_cast<const uint8_t*>(tool_mgr);
                e.tm_120 = *reinterpret_cast<const int32_t*>(p + 0x120);
                e.tm_148 = *reinterpret_cast<const int32_t*>(p + 0x148);
                e.tm_14c = *reinterpret_cast<const int32_t*>(p + 0x14C);
                e.tm_1a0 = *(p + 0x1A0);
            } __except (EXCEPTION_EXECUTE_HANDLER) {}
        }
        void* frames[8]{};
        const USHORT nf = RtlCaptureStackBackTrace(2u, 5u, frames, nullptr);
        const uintptr_t base = g_exe_base;
        for (USHORT i = 0; i < nf && i < 5u; ++i) {
            const uintptr_t a = reinterpret_cast<uintptr_t>(frames[i]);
            e.rva[i] = (base && a >= base && (a - base) < 0x10000000ULL) ? static_cast<uint64_t>(a - base) : static_cast<uint64_t>(a);
        }
        wstr_to_utf8(from_name, e.from_tool, sizeof(e.from_tool));
        wstr_to_utf8(to_name,   e.to_tool,   sizeof(e.to_tool));
        AcquireSRWLockExclusive(&lock);
        evs[head] = e;
        head = (head + 1u) % kCap;
        if (count < kCap) ++count;
        ReleaseSRWLockExclusive(&lock);
        dirty.store(true, std::memory_order_release);
    }

    // Background-safe async flush (NEVER called synchronously on UI thread!)
    void flush_if_dirty(bool force = false) noexcept {
        if (!force && !dirty.exchange(false, std::memory_order_acq_rel)) return;
        if (force) dirty.store(false, std::memory_order_release);
        ToolSwitchTraceEvent snap[kCap]{};
        uint32_t snap_count = 0u;
        uint32_t snap_head  = 0u;
        AcquireSRWLockShared(&lock);
        snap_count = count;
        snap_head  = head;
        if (snap_count > 0u) {
            std::memcpy(snap, evs, sizeof(evs));
        }
        ReleaseSRWLockShared(&lock);
        if (snap_count == 0u) return;

        FILE* f = nullptr;
        if (_wfopen_s(&f, paths::tool_switch_trace_path(), L"wb") != 0 || !f) return;
        std::fprintf(f, "# CSP-Turbo Tool Switch & Shortcut Trace (last %u events)\n", snap_count);
        const uint32_t start = (snap_count < kCap) ? 0u : snap_head;
        uint64_t prev_ms = 0ULL;
        for (uint32_t i = 0; i < snap_count; ++i) {
            const auto& e = snap[(start + i) % kCap];
            const uint64_t dt = (prev_ms && e.tick_ms >= prev_ms) ? (e.tick_ms - prev_ms) : 0ULL;
            prev_ms = e.tick_ms;
            if (e.kind == 1u || e.kind == 2u) {
                char kname[16]{};
                if (e.vk >= '0' && e.vk <= 'Z') std::snprintf(kname, sizeof(kname), "'%c'", static_cast<char>(e.vk));
                else std::snprintf(kname, sizeof(kname), "0x%02X", e.vk);
                std::fprintf(f, "[t=%llu +%llums] %-6s vk=%-4s mods=0x%X age=%dms held=%ums\n",
                    static_cast<unsigned long long>(e.tick_ms),
                    static_cast<unsigned long long>(dt),
                    (e.kind == 1u) ? "KEYDN" : "KEYUP",
                    kname, static_cast<unsigned>(e.mods), e.age_ms, e.held_ms);
            } else if (e.kind == 3u) {
                std::fprintf(f, "[t=%llu +%llums] SWITCH [%s] -> [%s] rc=%d mods=0x%X tm(120=%d 148=%d 14c=%d 1a0=0x%02X) rvas=0x%llX,0x%llX,0x%llX,0x%llX,0x%llX\n",
                    static_cast<unsigned long long>(e.tick_ms),
                    static_cast<unsigned long long>(dt),
                    e.from_tool[0] ? e.from_tool : "(none)",
                    e.to_tool[0] ? e.to_tool : "(none)",
                    e.rc, static_cast<unsigned>(e.mods),
                    e.tm_120, e.tm_148, e.tm_14c, static_cast<unsigned>(e.tm_1a0),
                    static_cast<unsigned long long>(e.rva[0]),
                    static_cast<unsigned long long>(e.rva[1]),
                    static_cast<unsigned long long>(e.rva[2]),
                    static_cast<unsigned long long>(e.rva[3]),
                    static_cast<unsigned long long>(e.rva[4]));
            }
        }
        std::fclose(f);
    }
};
static ToolSwitchTraceRing g_tool_switch_trace;
static FreezeSpikeRing     g_freeze_spikes;

static int32_t __fastcall detour_select_subtool(void* tool_mgr, BoostSharedPtr* node_byval) {
    const bool has_node = (tool_mgr && node_byval && node_byval->ptr);
    std::wstring prev_name;
    if (has_node) {
        // Seed initial active tool BEFORE CSP's first switch so RestorePreviousTool works on the very first switch!
        g_expanded_actions.seed_tool_history_if_empty();
        std::wstring pu;
        prev_name = g_expanded_actions.get_current_tool_label_and_uuid(pu);
    }
    const int32_t rc = g_orig_select_subtool(tool_mgr, node_byval);
    if (has_node) {
        if (g_smart_fill.has_active_session()) {
            g_smart_fill.commit_and_clear_session(true);
        }
        std::wstring tuuid;
        std::wstring tname = g_expanded_actions.get_current_tool_label_and_uuid(tuuid);
        g_tool_switch_trace.record_select_subtool(tool_mgr, prev_name, tname, rc);
        g_expanded_actions.on_manual_subtool_event(tuuid, tname);
    }
    const bool live_bsl = g_live_enabled.load(std::memory_order_relaxed) &&
                          g_cfg.enabled && g_cfg_ext.exp_brush_size_lock;
    g_brush_size_lock.on_subtool_selected(live_bsl);
    return rc;
}

static void __fastcall detour_tool_prop_notify(void* tm, int32_t prop_id, BoostSharedPtr* vd_byval) {
    // Capture BEFORE forwarding to original because PWToolManager::NotifyVariantPropChanged consumes/releases vd_byval!
    if (g_expanded_actions.is_recording_fast()) {
        g_expanded_actions.on_tool_prop_changed_event(tm, prop_id, vd_byval);
    }
    g_orig_tool_prop_notify(tm, prop_id, vd_byval);
}

// ============================================================================
// ENGINE 28 DETOUR: Fast Zero-Alloc RFC 1951 Inflate (PWZLib::InflateCore @ 0x143416270)
// ============================================================================
static void __fastcall detour_pwzlib_inflate_core(
    void*       unused_this,
    const void* src,
    void*       dst,
    uint32_t    src_len,
    uint32_t    dst_len,
    int32_t     raw_deflate,
    void*       scratch,
    uint32_t    scratch_len
) {
    if (g_live_enabled.load(std::memory_order_relaxed) && g_cfg.accel_fast_inflate) {
        if (try_fast_pwzlib_inflate(src, dst, src_len, dst_len, raw_deflate, g_stats, g_cfg.enable_stats)) {
            return;
        }
    }
    g_orig_pwzlib_inflate(unused_this, src, dst, src_len, dst_len, raw_deflate, scratch, scratch_len);
}

// ============================================================================
// ENGINE 29 DETOUR: AVX2 SIMD Adler-32 (PWZLib::Adler32 @ 0x143415DB0)
// ============================================================================
static uint32_t __fastcall detour_pwzlib_adler32(const void* data, uint32_t len) {
    if (g_live_enabled.load(std::memory_order_relaxed) && g_cfg.accel_avx2_adler32) {
        if (g_cfg.enable_stats) {
            g_stats.avx2_adler32_calls.fetch_add(1, std::memory_order_relaxed);
            g_stats.avx2_adler32_bytes.fetch_add(len, std::memory_order_relaxed);
        }
        return avx2_adler32(1u, reinterpret_cast<const uint8_t*>(data), static_cast<size_t>(len));
    }
    return g_orig_pwzlib_adler32(data, len);
}

// ============================================================================
// ENGINE 30 DETOURS: Sequential-Scan File I/O Booster (0x1420FDD20 + CreateFileW IAT)
// ============================================================================
static HANDLE WINAPI iat_CreateFileW(
    LPCWSTR               lpFileName,
    DWORD                 dwDesiredAccess,
    DWORD                 dwShareMode,
    LPSECURITY_ATTRIBUTES lpSecurityAttributes,
    DWORD                 dwCreationDisposition,
    DWORD                 dwFlagsAndAttributes,
    HANDLE                hTemplateFile
) {
    if (t_pwfile_ro_seq_open &&
        (dwDesiredAccess == GENERIC_READ) &&
        (dwFlagsAndAttributes & (FILE_FLAG_RANDOM_ACCESS | FILE_FLAG_NO_BUFFERING | FILE_FLAG_OVERLAPPED)) == 0) {
        dwFlagsAndAttributes |= FILE_FLAG_SEQUENTIAL_SCAN;
        if (g_cfg.enable_stats) {
            g_stats.seq_file_opens.fetch_add(1, std::memory_order_relaxed);
        }
    }
    return g_orig_CreateFileW(
        lpFileName, dwDesiredAccess, dwShareMode, lpSecurityAttributes,
        dwCreationDisposition, dwFlagsAndAttributes, hTemplateFile
    );
}

static void* __fastcall detour_pwfile_create_wrapper(
    const void* pwstr_path, uint32_t disp_mode, uint32_t access_mode, uint32_t flags
) {
    const bool boost = g_live_enabled.load(std::memory_order_relaxed) &&
                       g_cfg.accel_seq_file_io &&
                       (access_mode == 1u) && (flags == 0u);
    const bool prev = t_pwfile_ro_seq_open;
    if (boost) t_pwfile_ro_seq_open = true;
    void* ret = g_orig_pwfile_create(pwstr_path, disp_mode, access_mode, flags);
    t_pwfile_ro_seq_open = prev;
    return ret;
}

// ============================================================================
// ENGINE 31a DETOUR: Skip Empty Startup Font Scans (AddFontResourceExW_Loop @ 0x141B6B460)
// ============================================================================
static bool is_font_vec_empty_seh(const void* font_files_vec) noexcept {
    __try {
        if (!font_files_vec) return false;
        const auto* beg = *reinterpret_cast<const uint8_t* const*>(font_files_vec);
        const auto* end = *reinterpret_cast<const uint8_t* const*>(reinterpret_cast<const uint8_t*>(font_files_vec) + 8);
        return (end <= beg);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static void __fastcall detour_add_font_resource_loop(void* font_files_vec, void* out_added_list, void* arg3) {
    if (g_live_enabled.load(std::memory_order_relaxed) && g_cfg.accel_startup_font_skip) {
        if (is_font_vec_empty_seh(font_files_vec)) {
            if (g_cfg.enable_stats) {
                g_stats.startup_font_skips.fetch_add(1, std::memory_order_relaxed);
            }
            return;
        }
    }
    g_orig_add_font_loop(font_files_vec, out_added_list, arg3);
}

// ============================================================================
// ENGINE 33 DETOUR: Bit-Exact AVX2 + 64KB LUT 3D Readback Un-Premultiply (0x1426B6C30)
// ============================================================================
static int32_t __fastcall detour_copy_3d_readback(
    const int32_t* mode_obj,
    void**         dst_offscreen_sp,
    int32_t        src_w,
    int32_t        src_h,
    const uint8_t* src_rgba,
    const int32_t* dst_rect
) {
    if (g_live_enabled.load(std::memory_order_relaxed) && g_cfg.accel_gl_unpremul_avx2) {
        const int32_t rc = g_unpremul_3d.run_seh(
            mode_obj, dst_offscreen_sp, src_w, src_h, src_rgba, dst_rect,
            g_stats, g_cfg.enable_stats
        );
        if (rc >= 0) return rc;
    }
    return g_orig_copy3d_readback(mode_obj, dst_offscreen_sp, src_w, src_h, src_rgba, dst_rect);
}

// ============================================================================
// LIVE DOCKABLE TURBO FEATURES PANEL UI-THREAD DISPATCHER (v3.3.8)
// ============================================================================
static HWND resolve_csp_owner_hwnd() noexcept {
    const uint64_t seen = g_stats.main_hwnd_seen.load(std::memory_order_relaxed);
    if (seen != 0) {
        HWND h = reinterpret_cast<HWND>(static_cast<uintptr_t>(seen));
        if (IsWindow(h)) return h;
    }
    HWND fg = GetForegroundWindow();
    if (fg) {
        DWORD pid = 0;
        GetWindowThreadProcessId(fg, &pid);
        if (pid == GetCurrentProcessId()) {
            HWND root = GetAncestor(fg, GA_ROOTOWNER);
            return (root && IsWindow(root)) ? root : fg;
        }
    }
    return nullptr;
}

// Per-generation callback table helpers (each generation binds its own local instances!)
static void gen_cb_on_smooth_tick() {
    // Also opportunistically reclaim idle Engine 82 / 81c VRAM on the UI thread (zero D3D thread races!)
    const uint64_t now = GetTickCount64();
    const bool mp = g_mem_pressure.under_pressure();
    const bool keep_d3d_dev = (g_cfg_ext.exp_viewport_d3d11_flip != 0);
    g_gpu_playback.maybe_reclaim_idle_vram(now, g_d3d11_presenter, mp, 45000ULL, keep_d3d_dev);
    g_gpu_bicubic.maybe_reclaim_idle_vram(now, mp);
    if (g_live_enabled.load(std::memory_order_relaxed) && g_cfg.smooth_zoom_rotate) {
        g_smooth_viewport.on_tick_ui_thread(
            g_orig_canvas_set_zoom, g_orig_canvas_set_rot, g_stats, g_cfg.enable_stats
        );
    } else {
        g_smooth_viewport.cancel_on_ui_thread();
    }
}

static void gen_cb_on_cancel_smooth() {
    g_smooth_viewport.cancel_on_ui_thread();
}

static void gen_cb_on_flush_toolopt() {
    g_toolopt_coalescer.flush_on_ui_thread(
        g_orig_update_toolprop, g_orig_rebuild_toolopt, g_stats, g_cfg.enable_stats
    );
    const bool live_bsl = g_live_enabled.load(std::memory_order_relaxed) &&
                          g_cfg.enabled && g_cfg_ext.exp_brush_size_lock;
    g_brush_size_lock.on_tool_prop_rebuilt(live_bsl);
}

static void gen_cb_on_clear_caches() {
    g_tool_vdata_resolver.clear_cache();
    g_modkey_tool_mgr.store(nullptr, std::memory_order_release);
    g_comp_cache.clear();
    g_render3d_cache.clear();
    g_ui_cache.release_all();
    g_extchunk_cache.clear();
    g_tl_ui_turbo.reset_tracking();
    g_cel_label_cache.clear();
    g_guide_layer_cache.clear();
    g_layer_propset_fast.clear_cache();
    g_gpu_scene_gen.fetch_add(1, std::memory_order_release);
    g_canvas_content_gen.fetch_add(1, std::memory_order_release);
    g_gpu_canvas_write_dirty.store(true, std::memory_order_release);
    g_d3d11_presenter.invalidate_canvas_cache();
    g_tl_track_color_cache.clear();
    g_tl_find_track_cache.clear();
    g_tl_layer_color_cache.clear();
    g_tl_scroll_cache.release_all();
    g_timeline_gpu.invalidate_sources();
    g_gpu_playback.release_all(g_d3d11_presenter, false);
    g_gpu_bicubic.reset_caches();
}

static void gen_cb_on_deactivate() {
    g_wave_b_deactivated.store(true, std::memory_order_release);
    g_empty_eye_msg.destroy();
    g_empty_eye_last_view.store(nullptr, std::memory_order_release);
    g_empty_eye_force_repaint.store(false, std::memory_order_release);
    g_tool_vdata_resolver.clear_cache();
    g_modkey_tool_mgr.store(nullptr, std::memory_order_release);
    g_autobench.stop();
    g_wmpaint_sampler.stop_and_wait();
    // Release Engine 82 VRAM BEFORE shutting down D3D11FlipPresenter's shared ID3D11Device!
    // P0-3 teardown order: TimelineGpu.shutdown -> GpuPlayback.release_all -> CompositionHost.unmount_all
    // -> presenter.shutdown
    g_timeline_gpu.shutdown();
    g_gpu_playback.release_all(g_d3d11_presenter, false);
    g_composition_host.unmount_all(false);
    g_d3d11_presenter.shutdown(false);
    g_gpu_bicubic.shutdown(false);
    g_redo_recovery.shutdown_release_all();
    sf::fill::smart::clearSmartFillScratchPool();
    g_guide_layer_cache.clear();
    g_layer_propset_fast.clear_cache();
    g_tl_scroll_cache.release_all();
    shift_line_pressure_engine().cancel_deferred();
    shift_line_pressure_engine().disarm_replay_shift_gate();
    flush_wave_b_stats_log(true);
    VersionAndTraceManager::uninstall_crash_handlers();
    if (g_ux_ms_dispose_slot && g_orig_ux_ms_dispose) {
        patch_ux_ms_dispose_slot(g_ux_ms_dispose_slot, reinterpret_cast<void*>(g_orig_ux_ms_dispose));
        g_ux_ms_dispose_slot = nullptr;
    }
    GlStateShadowTurbo::uninstall();
    g_tl_ui_turbo.reset_tracking();
    g_cel_label_cache.clear();
    g_expanded_actions.deactivate_runtime_only();
    g_temp_loop.shutdown();
    g_cmdbar_groups.shutdown();
    g_brush_size_lock.shutdown(false);
    g_vertical_panel_dock.shutdown();
    g_layer_select_popup.shutdown(false);
    playback_release_all();
    fg_timer_set(false);
    g_fast_canvas_pool.shutdown(false);
    g_resample_pool.shutdown(false);
    g_smooth_viewport.cancel_on_ui_thread();
    g_smooth_viewport.shutdown(false);
    g_toolopt_coalescer.shutdown(false);
    g_comp_cache.clear();
    g_render3d_cache.clear();
    g_ui_cache.release_all();
    g_extchunk_cache.clear();
}

static ActiveGenCallbacks make_this_gen_callbacks() noexcept {
    ActiveGenCallbacks cb{};
    cb.on_smooth_tick   = &gen_cb_on_smooth_tick;
    cb.on_cancel_smooth = &gen_cb_on_cancel_smooth;
    cb.on_flush_toolopt = &gen_cb_on_flush_toolopt;
    cb.on_clear_caches  = &gen_cb_on_clear_caches;
    cb.on_deactivate    = &gen_cb_on_deactivate;
    cb.version_str      = kTurboVersionStr;
    return cb;
}

static int invoke_hot_attach_seh(CspTurboHotAttachFn fn, HotReloadHostContext* ctx) noexcept {
    __try {
        return fn(ctx);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -999;
    }
}

static void do_hot_reload_on_ui_thread(PendingHotReload* pending) {
    if (!pending) {
        g_hot_reload_in_flight.store(false, std::memory_order_release);
        return;
    }

    // Pause active generation's pacer & free its local tile cache before swapping hooks
    if (g_active_gen_cb.on_deactivate) {
        g_active_gen_cb.on_deactivate();
    }

    HotReloadHostContext ctx{};
    ctx.abi_version           = kHotReloadAbiVersion;
    ctx.generation            = pending->gen;
    ctx.cfg_cap_bytes         = sizeof(PaddedTurboConfig);
    ctx.stats_cap_bytes       = sizeof(PaddedTurboStats);
    ctx.exe_base              = reinterpret_cast<uint8_t*>(g_exe_base);
    ctx.ui_msg_hwnd           = g_ui_panel_msg_hwnd.load(std::memory_order_acquire);
    ctx.ui_tid                = GetCurrentThreadId();
    ctx.hook_pool             = g_hot_pool;
    ctx.shared_cfg            = g_p_cfg;
    ctx.shared_stats          = g_p_stats;
    ctx.shared_live_enabled   = g_p_live_enabled;
    ctx.shared_pool           = g_p_pool;
    ctx.shared_pfor_pool      = g_p_pfor_pool;
    ctx.shared_slab_pool      = g_p_slab_pool;
    ctx.shared_inv_coalescer  = g_p_inv_coalescer;
    ctx.shared_features_panel = g_p_features_panel;
    ctx.shared_file_history   = g_p_file_history;
    ctx.shared_auto_tool      = g_p_auto_tool;
    ctx.fn_log_init           = &log_init;

    const int rc = invoke_hot_attach_seh(pending->fn_attach, &ctx);
    if (rc > 0) {
        g_active_gen_cb = ctx.out_callbacks;
        std::memcpy(g_loaded_core_sha256, pending->sha256_hex, 65);
        g_stats.hot_reload_gen.store(pending->gen, std::memory_order_relaxed);
        g_stats.hot_reload_count.fetch_add(1, std::memory_order_relaxed);
        hot_reload_sec::log_hot_reload_event("HOT_RELOADED_OK", pending->gen, pending->size_bytes,
                                             pending->sha256_hex, pending->shadow_path);
        char msg[256]{};
        std::snprintf(msg, sizeof(msg),
                      "[CSP-Turbo Hot-Reload] Generation #%u ACTIVE live (v%s, %d engines, sha=%.12s...)",
                      pending->gen,
                      g_active_gen_cb.version_str ? g_active_gen_cb.version_str : "?",
                      rc, pending->sha256_hex);
        log_init(msg);
        // Note: hot_attach_impl() now plays the reliable PCM16 hot-reload chime directly!
        refresh_title_tag();
        if (g_cfg.enable_stats) {
            write_stats_snapshot(paths::stats_path(), g_stats, g_active_gen_cb.version_str ? g_active_gen_cb.version_str : kTurboVersionStr);
        }
    } else {
        // Restore previous generation callbacks if Gen N attach failed (old hooks stayed untouched!)
        hot_reload_sec::log_hot_reload_event("HOT_ATTACH_FAILED", pending->gen, pending->size_bytes,
                                             pending->sha256_hex, pending->shadow_path,
                                             static_cast<DWORD>(rc < 0 ? -rc : rc));
        play_turbo_sound(TurboSoundId::HotReloadFail);
    }

    delete pending;
    g_hot_reload_in_flight.store(false, std::memory_order_release);
}

// Compile-time guardrail: every WM_APP message ID handled by ui_panel_msg_wnd_proc must be unique.
static_assert(kMsgFeaturesPanelAction != kMsgHotReload, "WM_APP collision: FeaturesPanelAction vs HotReload");
static_assert(kMsgFeaturesPanelAction != ToolPropertyRebuildCoalescer::kMsgFlushToolOptRebuild, "WM_APP collision: FeaturesPanelAction vs FlushToolOptRebuild");
static_assert(kMsgFeaturesPanelAction != SmoothViewportEngine::kMsgSmoothTick, "WM_APP collision: FeaturesPanelAction vs SmoothTick");
static_assert(kMsgHotReload != ToolPropertyRebuildCoalescer::kMsgFlushToolOptRebuild, "WM_APP collision: HotReload vs FlushToolOptRebuild");
static_assert(kMsgHotReload != SmoothViewportEngine::kMsgSmoothTick, "WM_APP collision: HotReload vs SmoothTick");
static_assert(ToolPropertyRebuildCoalescer::kMsgFlushToolOptRebuild != SmoothViewportEngine::kMsgSmoothTick, "WM_APP collision: FlushToolOptRebuild vs SmoothTick");
static_assert(ToolPropertyRebuildCoalescer::kMsgFlushToolOptRebuild != kMsgEmptyEyeRecheck, "WM_APP collision: FlushToolOptRebuild vs EmptyEyeRecheck");

static LRESULT CALLBACK ui_panel_msg_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == kMsgHotReload) {
        do_hot_reload_on_ui_thread(reinterpret_cast<PendingHotReload*>(lp));
        return 0;
    }
    if (msg == kMsgFeaturesPanelAction) {
        const int action = static_cast<int>(wp);
        g_pending_panel_action.store(0, std::memory_order_relaxed);
        HWND owner = resolve_csp_owner_hwnd();
        if (action == 1) {
            g_features_panel.toggle(owner, g_cfg);
        } else if (action == 2) {
            g_features_panel.show(owner, g_cfg);
        }
        return 0;
    }
    if (msg == ToolPropertyRebuildCoalescer::kMsgFlushToolOptRebuild) {
        if (g_active_gen_cb.on_flush_toolopt) {
            g_active_gen_cb.on_flush_toolopt();
        } else {
            gen_cb_on_flush_toolopt();
        }
        return 0;
    }
    if (msg == SmoothViewportEngine::kMsgSmoothTick) {
        if (g_active_gen_cb.on_smooth_tick) {
            g_active_gen_cb.on_smooth_tick();
        } else {
            gen_cb_on_smooth_tick();
        }
        return 0;
    }
    if (msg == WM_ENDSESSION || msg == WM_QUERYENDSESSION) {
        g_file_history.mark_clean_exit_fast();
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// ============================================================================
// ENGINE 36 DETOURS (v3.4.1): Tool Property UI Rebuild Burst Coalescer
// ============================================================================
static void __fastcall detour_update_tool_prop_view(BoostSharedPtr* view_sp) {
    g_toolopt_coalescer.on_update_view(
        g_orig_update_toolprop,
        view_sp,
        g_ui_panel_msg_hwnd.load(std::memory_order_acquire),
        g_ui_tid.load(std::memory_order_relaxed),
        g_live_enabled.load(std::memory_order_relaxed) && g_cfg.accel_toolopt_coalesce,
        g_stats,
        g_cfg.enable_stats
    );
    const bool live_bsl = g_live_enabled.load(std::memory_order_relaxed) &&
                          g_cfg.enabled && g_cfg_ext.exp_brush_size_lock;
    g_brush_size_lock.on_tool_prop_rebuilt(live_bsl);
}

static void __fastcall detour_rebuild_tool_opt_ctrls(
    BoostSharedPtr* sp, int32_t a2, int32_t a3, int32_t a4, int32_t a5
) {
    g_toolopt_coalescer.on_rebuild_opts(
        g_orig_rebuild_toolopt,
        sp, a2, a3, a4, a5,
        g_ui_panel_msg_hwnd.load(std::memory_order_acquire),
        g_ui_tid.load(std::memory_order_relaxed),
        g_live_enabled.load(std::memory_order_relaxed) && g_cfg.accel_toolopt_coalesce,
        g_stats,
        g_cfg.enable_stats
    );
    const bool live_bsl = g_live_enabled.load(std::memory_order_relaxed) &&
                          g_cfg.enabled && g_cfg_ext.exp_brush_size_lock;
    g_brush_size_lock.on_tool_prop_rebuilt(live_bsl);
}

// ============================================================================
// FEATURE 6 DETOURS (v3.5.0): Smooth Viewport Zoom & Rotate (165Hz Monitor-Matched)
// ============================================================================
static double __fastcall detour_canvas_get_scale(BoostSharedPtr* view_sp) {
    if (view_sp && view_sp->ptr && view_sp->ctrl &&
        GetCurrentThreadId() == g_ui_tid.load(std::memory_order_relaxed)) {
        g_smooth_viewport.note_view_sp(view_sp);
    }
    return g_orig_canvas_get_scale(view_sp);
}

static void __fastcall detour_canvas_set_zoom(
    BoostSharedPtr* view_sp,
    double          scale_pct,
    int32_t         is_relative,
    const int32_t*  anchor_pt
) {
    const uint64_t now_ms = GetTickCount64();
    g_gpu_last_pan_zoom_ms.store(now_ms, std::memory_order_relaxed);
    g_gpu_vp_xform_active_until_ms.store(now_ms + 70ULL, std::memory_order_relaxed);
    g_smooth_viewport.on_set_zoom(
        g_orig_canvas_set_zoom,
        view_sp,
        scale_pct,
        is_relative,
        anchor_pt,
        g_live_enabled.load(std::memory_order_relaxed) && g_cfg.smooth_zoom_rotate,
        g_cfg.smooth_zoom_speed,
        g_stats,
        g_cfg.enable_stats
    );
}

static void __fastcall detour_canvas_set_rot(
    BoostSharedPtr* view_sp,
    double          angle_deg,
    int32_t         is_relative
) {
    const uint64_t now_ms = GetTickCount64();
    g_gpu_last_pan_zoom_ms.store(now_ms, std::memory_order_relaxed);
    g_gpu_vp_xform_active_until_ms.store(now_ms + 70ULL, std::memory_order_relaxed);
    const bool live = g_live_enabled.load(std::memory_order_relaxed);
    g_smooth_viewport.on_set_rotation(
        g_orig_canvas_set_rot,
        view_sp,
        angle_deg,
        is_relative,
        live && g_cfg.smooth_zoom_rotate,
        live && g_cfg.rotate_from_drag_start,
        g_cfg.smooth_zoom_speed,
        g_stats,
        g_cfg.enable_stats
    );
}

// ============================================================================
// FEATURE 7 DETOURS (v3.5.3): Rotate From Center of Mouse Drag Start
//   RotateTool::MouseDown (0x1430C2B00) & RotateTool::MouseDrag (0x1430C2DB0)
// ============================================================================
static void __fastcall detour_rotate_tool_down(
    void*    tool_state,
    void*    event_ctx,
    int32_t* out_handled
) {
    const bool en = g_live_enabled.load(std::memory_order_relaxed) && g_cfg.rotate_from_drag_start;
    g_smooth_viewport.on_rotate_tool_mouse_down(tool_state, event_ctx, en);
    g_orig_rotate_tool_down(tool_state, event_ctx, out_handled);
}

static void __fastcall detour_rotate_tool_drag(
    void* tool_state,
    void* event_ctx
) {
    const uint64_t now_ms = GetTickCount64();
    g_gpu_last_pan_zoom_ms.store(now_ms, std::memory_order_relaxed);
    g_gpu_vp_xform_active_until_ms.store(now_ms + 70ULL, std::memory_order_relaxed);
    const bool en = g_live_enabled.load(std::memory_order_relaxed) && g_cfg.rotate_from_drag_start;
    SmoothViewportEngine::ScopedRotateToolDrag drag_guard(&g_smooth_viewport, tool_state, event_ctx, en);
    g_orig_rotate_tool_drag(tool_state, event_ctx);
}

static void __cdecl on_process_atexit() {
    g_file_history.mark_clean_exit_fast();
}

static void create_ui_panel_msg_hwnd() noexcept {
    if (g_ui_panel_msg_hwnd.load(std::memory_order_acquire) != nullptr) return;
    static wchar_t kCls[64]{};
    if (kCls[0] == L'\0') {
        std::swprintf(kCls, 64, L"CSPTurboPanelDispatchMsg_%p",
                      reinterpret_cast<const void*>(&ui_panel_msg_wnd_proc));
    }
    WNDCLASSEXW wc{};
    wc.cbSize        = sizeof(wc);
    wc.lpfnWndProc   = &ui_panel_msg_wnd_proc;
    wc.hInstance     = GetModuleHandleW(nullptr);
    wc.lpszClassName = kCls;
    RegisterClassExW(&wc);
    HWND h = CreateWindowExW(0, kCls, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (h) {
        g_ui_panel_msg_hwnd.store(h, std::memory_order_release);
        g_smooth_viewport.set_pacer_target(h, GetCurrentThreadId());
    }
}

static void open_features_panel_from_prefs() {
    g_features_panel.show(resolve_csp_owner_hwnd(), g_cfg);
}

// ============================================================================
// ENGINE 34a DETOURS: In-RAM ExternalChunk Index Cache (0x143B4B060 / 4E010 / 4B09E0)
// ============================================================================
static int32_t __fastcall detour_read_chunk_slot(void* slot, void* out_buf, const char* id, uint32_t id_len) {
    if (g_live_enabled.load(std::memory_order_relaxed) && g_cfg.accel_extchunk_cache) {
        return g_extchunk_cache.read_chunk_slot(
            g_orig_read_chunk_slot, slot, out_buf, id, id_len, g_stats, g_cfg.enable_stats
        );
    }
    return g_orig_read_chunk_slot(slot, out_buf, id, id_len);
}

static int32_t __fastcall detour_exec_chunk_sql_rw(void* db, void* pw_sql) {
    g_extchunk_cache.invalidate_db(db);
    return g_orig_exec_chunk_sql_rw(db, pw_sql);
}

static int __fastcall detour_sqlite_close_impl(void* db, int force_zombie) {
    g_extchunk_cache.invalidate_db(db);
    return g_orig_sqlite_close(db, force_zombie);
}

// ============================================================================
// ENGINE 35a/b/c DETOURS: Lock-Free Ancestor Walk + AVX2 Bounds & Uniform Tile Checks
// ============================================================================
static int32_t __fastcall detour_ancestor_flag16c(void* layer) {
    if (g_live_enabled.load(std::memory_order_relaxed) && g_cfg.accel_ancestor_flag_walk) {
        return fast_has_ancestor_flag16c(layer, g_stats, g_cfg.enable_stats);
    }
    return g_orig_ancestor_flag(layer);
}

static int32_t __fastcall detour_offscreen_bounds_scan(
    void*          self,
    int32_t*       out_rect,
    void*          lock_obj,
    const int32_t* search_rect,
    int32_t        use_rgb,
    const uint8_t* bg_pixel,
    int32_t        null_tile_nonempty
) {
    if (g_live_enabled.load(std::memory_order_relaxed) && g_cfg.accel_bounds_scan_avx2) {
        return g_offscreen_scan.offscreen_bounds_scan(
            g_orig_offscreen_bounds, self, out_rect, lock_obj, search_rect,
            use_rgb, bg_pixel, null_tile_nonempty, g_stats, g_cfg.enable_stats
        );
    }
    return g_orig_offscreen_bounds(self, out_rect, lock_obj, search_rect, use_rgb, bg_pixel, null_tile_nonempty);
}

static int32_t __fastcall detour_uniform_tile_check(void* lock_obj, const int32_t* rect, uint8_t byte_val) {
    if (g_live_enabled.load(std::memory_order_relaxed) && g_cfg.accel_uniform_tile_avx2) {
        return g_offscreen_scan.uniform_tile_check(
            g_orig_uniform_tile, lock_obj, rect, byte_val, g_stats, g_cfg.enable_stats
        );
    }
    return g_orig_uniform_tile(lock_obj, rect, byte_val);
}

static void __fastcall detour_area_box_resample(
    void*          self,
    const int32_t* src_rect,
    const int32_t* dst_rect,
    double         scale_x,
    double         scale_y,
    double         off_x,
    double         off_y
) {
    ScopedRbSubTimer rb_sub(&tl_rf.area_off_ticks, &tl_rf.area_off_calls);
    const bool track_out = !tl_rf.active && g_live_enabled.load(std::memory_order_relaxed) &&
                           (GetCurrentThreadId() == g_canvas_blit_tid.load(std::memory_order_relaxed));
    const uint64_t ot0 = track_out ? rb_qpc_now() : 0ULL;
    if (g_live_enabled.load(std::memory_order_relaxed) && g_cfg.accel_area_resample) {
        g_area_resample.resample(
            g_orig_area_resample, self, src_rect, dst_rect, scale_x, scale_y, off_x, off_y,
            g_stats, g_cfg.enable_stats
        );
    } else {
        g_orig_area_resample(self, src_rect, dst_rect, scale_x, scale_y, off_x, off_y);
    }
    if (track_out) {
        const uint64_t ot1 = rb_qpc_now();
        g_outside_area_calls.fetch_add(1, std::memory_order_relaxed);
        if (ot1 > ot0) g_outside_area_us.fetch_add(rb_qpc_to_us(ot1 - ot0), std::memory_order_relaxed);
    }
}

static void __fastcall detour_bicubic_resample(
    void*          self,
    const int32_t* src_rect,
    const int32_t* dst_rect,
    double         scale_x,
    double         scale_y,
    double         off_x,
    double         off_y
) {
    if (g_live_enabled.load(std::memory_order_relaxed) && g_cfg_ext.exp_bicubic_resample_avx2) {
        g_bicubic_resample.resample(
            g_orig_bicubic_resample, self, src_rect, dst_rect, scale_x, scale_y, off_x, off_y,
            g_cfg.enable_stats
        );
    } else {
        g_orig_bicubic_resample(self, src_rect, dst_rect, scale_x, scale_y, off_x, off_y);
    }
}

static int32_t __fastcall detour_resample_rect(
    void*         self,
    const double* dst_bounds_d,
    int32_t*      dst_clip_rect,
    int32_t       mode,
    int32_t       flip_x,
    int32_t       flip_y
) {
    if (g_live_enabled.load(std::memory_order_relaxed) && g_cfg_ext.exp_bicubic_resample_avx2) {
        // Gate Engine 81c GPU offload strictly to multi-frame PlayStartCmd pre-renders where
        // persistent VRAM uploads amortize across dozens/hundreds of frames! Interactive pan/zoom,
        // drawing, and single-frame repaints run lock-free on 6-thread AVX2 Engine 81b (avoiding
        // cold-VRAM uploads after zoom mipmap switches, P8 GPU latency, and ParallelFor mutex stalls).
        GpuBicubicResampleEngine* gpu_eng = nullptr;
        if (g_cfg_ext.exp_gpu_bicubic_resample) {
            if (g_in_playback_prerender.load(std::memory_order_relaxed) > 0) {
                gpu_eng = &g_gpu_bicubic;
            } else if (g_cfg.enable_stats) {
                g_gpu_bicubic.bypass_interactive.fetch_add(1, std::memory_order_relaxed);
            }
        }
        g_resample_pool.ensure_init(0, true, 1500u, false);
        return g_resample_rect.resample_rect(
            g_orig_resample_rect, &g_resample_pool, self, dst_bounds_d, dst_clip_rect, mode, flip_x, flip_y,
            g_cfg.enable_stats, gpu_eng
        );
    }
    return g_orig_resample_rect(self, dst_bounds_d, dst_clip_rect, mode, flip_x, flip_y);
}

static void __fastcall detour_bilinear_resample(
    void*          self,
    const int32_t* src_rect,
    const int32_t* dst_rect,
    double         scale_x,
    double         scale_y,
    double         off_x,
    double         off_y
) {
    ScopedRbSubTimer rb_sub(&tl_rf.bil_off_ticks, &tl_rf.bil_off_calls);
    const bool track_out = !tl_rf.active && g_live_enabled.load(std::memory_order_relaxed) &&
                           (GetCurrentThreadId() == g_canvas_blit_tid.load(std::memory_order_relaxed));
    const uint64_t ot0 = track_out ? rb_qpc_now() : 0ULL;
    if (g_live_enabled.load(std::memory_order_relaxed) && g_cfg.accel_area_resample) {
        g_bilinear_resample.resample(
            g_orig_bilinear_resample, self, src_rect, dst_rect, scale_x, scale_y, off_x, off_y,
            g_stats, g_cfg.enable_stats
        );
    } else {
        g_orig_bilinear_resample(self, src_rect, dst_rect, scale_x, scale_y, off_x, off_y);
    }
    if (track_out) {
        const uint64_t ot1 = rb_qpc_now();
        g_outside_bil_calls.fetch_add(1, std::memory_order_relaxed);
        if (ot1 > ot0) g_outside_bil_us.fetch_add(rb_qpc_to_us(ot1 - ot0), std::memory_order_relaxed);
    }
}

static int32_t __fastcall detour_sql_schema_pair_find(
    const void* self,
    const void* str1,
    const void* str2
) {
    if (g_live_enabled.load(std::memory_order_relaxed) && g_cfg.accel_schema_cache) {
        return SqlSchemaPairHashCache::find_fast(self, str1, str2, &g_stats, g_cfg.enable_stats);
    }
    return g_orig_sql_schema_pair(self, str1, str2);
}

static int32_t __fastcall detour_ui_widget_tree_visible(const void* widget) {
    if (g_live_enabled.load(std::memory_order_relaxed) && g_cfg.accel_ui_tree_visible) {
        return fast_ui_widget_tree_visible(widget, g_stats, g_cfg.enable_stats);
    }
    return g_orig_ui_widget_vis(widget);
}

static uint64_t __fastcall detour_render3d_to_offscreen(
    void*          layer_sp,
    void*          scene_sp,
    void**         dst_off_sp,
    const int32_t* dirty_rect,
    const double*  offset_xy,
    void*          a6,
    double         scale,
    int32_t        render_id,
    int32_t        mode_flag,
    void*          progress_sp
) {
    ++t_in_composite_or_3d;
    // Always weak-track active 3D PWOffscreen*s so "Refresh Canvas Render Now" can invalidate them!
    if (dst_off_sp && *dst_off_sp) {
        g_render3d_cache.track_3d_offscreen_weak(dst_off_sp);
    }
    const bool live_on = g_live_enabled.load(std::memory_order_relaxed);
    // v3.5.50 Engine 32v2 (Hybrid 3D Stage 1): Keep hot-reloaded GL state shadow synced with live config,
    // verify GLEW .bss hook integrity in 1 cycle, and reset per-frame scalar cache on every 3D render!
    GlStateShadowTurbo::update_config(
        live_on && g_cfg.accel_gl_state_shadow,
        live_on && g_cfg.accel_gl_readpixels_flush,
        g_cfg.enable_stats
    );
    if (live_on && g_cfg.accel_gl_state_shadow) {
        GlStateShadowTurbo::on_3d_render_begin();
    }
    // Engine 51v4: Compatible with Engine 32v2 (which resets per-frame GL scalars, re-verifies
    // GLEW .bss hooks, and never skips wglMakeCurrent). Previously gated off whenever
    // accel_gl_state_shadow=1, leaving 3D tile caching completely disabled under default config!
    const bool use_r3d_cache = live_on && g_cfg_ext.exp_render3d_tile_cache;
    Render3DLayerTileCache::CallContext r3d_ctx;
    if (use_r3d_cache && dst_off_sp && *dst_off_sp) {
        const bool is_playing =
            (g_stats.playback_active_timers.load(std::memory_order_relaxed) > 0) ||
            (g_in_playback_prerender.load(std::memory_order_relaxed) > 0);
        const bool active_pure_raster = g_comp_cache.is_active_layer_pure_tile_backed_seh();
        g_render3d_cache.pre_pass(
            layer_sp, scene_sp, dst_off_sp, dirty_rect, offset_xy,
            scale, render_id, mode_flag, is_playing,
            &g_fast_canvas_pool, g_cfg.parallel_for_threads,
            r3d_ctx, g_stats, g_cfg.enable_stats, active_pure_raster
        );
    }

    // v3.5.48 Engine 51v4 Zero-OpenGL Fast Return:
    // If every tile in dirty_rect is already valid (or 100% hit from RAM cache), pass render_id=-1
    // to stock 0x1425D6020 -> cmp r15d, -1 at 0x1425D60B4 jumps directly to 0x1425D6AF6 (exact stock
    // shared_ptr release epilogue), skipping 100% of wglMakeCurrent, OpenGL draws, and glReadPixels!
    if (r3d_ctx.all_tiles_valid) {
        if (g_cfg.enable_stats) {
            g_stats.macro3d_skipped_valid.fetch_add(1, std::memory_order_relaxed);
        }
        const uint64_t ret_fast = g_orig_render3d_offscreen(
            layer_sp, scene_sp, dst_off_sp, dirty_rect, offset_xy, a6, scale, -1, mode_flag, progress_sp
        );
        --t_in_composite_or_3d;
        return ret_fast;
    }

    const auto prev = MacroTile3DRenderer::tl_scope_;
    // Pure stock passthrough when both experimental 3D engines (E38 macro-tile & E51 tile cache) are OFF!
    if (live_on && (g_cfg.accel_3d_macro_tile || use_r3d_cache) && dst_off_sp && *dst_off_sp) {
        MacroTile3DRenderer::ThreadScope sc{};
        sc.armed             = true;
        sc.enable_macro_tile = g_cfg.accel_3d_macro_tile;
        sc.holds_fbo_mutex   = true; // 0x1425D60F2 acquires 0x1455B17F0 mutex BEFORE 0x1433EBF00!
        sc.check_tile_valid  = true;
        sc.dst_offscreen     = *dst_off_sp;
        sc.scale             = scale;
        if (offset_xy) {
            const double ox = offset_xy[0];
            const double oy = offset_xy[1];
            const int32_t ix = static_cast<int32_t>(ox);
            const int32_t iy = static_cast<int32_t>(oy);
            sc.offset_exact = (static_cast<double>(ix) == ox && static_cast<double>(iy) == oy);
            sc.off_x = ix;
            sc.off_y = iy;
        }
        MacroTile3DRenderer::tl_scope_ = sc;
    }
    const bool prev_in_r3d_off = MacroTile3DRenderer::tl_in_render3d_offscreen_;
    MacroTile3DRenderer::tl_in_render3d_offscreen_ = true;
    MacroTile3DRenderer::tl_last_fbo_w_ = 0;
    MacroTile3DRenderer::tl_last_fbo_h_ = 0;
    const uint64_t prev_stock_tiles = g_stats.macro3d_stock_tiles.load(std::memory_order_relaxed);
    const uint64_t prev_passes      = g_stats.macro3d_batched_passes.load(std::memory_order_relaxed);
    LARGE_INTEGER t0{}, t1{}, freq{};
    static std::atomic<uint32_t> s_r3d_diag_logged{0};
    const bool want_diag = (s_r3d_diag_logged.load(std::memory_order_relaxed) < 24u);
    if (want_diag) {
        QueryPerformanceCounter(&t0);
    }
    const uint64_t ret = g_orig_render3d_offscreen(
        layer_sp, scene_sp, dst_off_sp, dirty_rect, offset_xy, a6, scale, render_id, mode_flag, progress_sp
    );
    MacroTile3DRenderer::tl_in_render3d_offscreen_ = prev_in_r3d_off;
    MacroTile3DRenderer::tl_scope_ = prev;
    if (want_diag) {
        QueryPerformanceCounter(&t1);
        QueryPerformanceFrequency(&freq);
        const uint32_t idx = s_r3d_diag_logged.fetch_add(1, std::memory_order_relaxed);
        if (idx < 24u && freq.QuadPart > 0) {
            const double ms = (static_cast<double>(t1.QuadPart - t0.QuadPart) * 1000.0) / static_cast<double>(freq.QuadPart);
            const int32_t rw = dirty_rect ? (dirty_rect[2] - dirty_rect[0]) : 0;
            const int32_t rh = dirty_rect ? (dirty_rect[3] - dirty_rect[1]) : 0;
            const uint64_t d_tiles  = g_stats.macro3d_stock_tiles.load(std::memory_order_relaxed) - prev_stock_tiles;
            const uint64_t d_passes = g_stats.macro3d_batched_passes.load(std::memory_order_relaxed) - prev_passes;
            char dbuf[288];
            std::snprintf(
                dbuf, sizeof(dbuf),
                "[3D-E61 #g%u #%u] %dx%d scale=%.3f fbo=%dx%d macro=%d gl_sh=%d ms=%.2f stock_tiles=%llu passes=%llu",
                g_my_generation, idx + 1u, rw, rh, scale,
                MacroTile3DRenderer::tl_last_fbo_w_, MacroTile3DRenderer::tl_last_fbo_h_,
                (live_on && g_cfg.accel_3d_macro_tile) ? 1 : 0,
                (live_on && g_cfg.accel_gl_state_shadow) ? 1 : 0,
                ms,
                static_cast<unsigned long long>(d_tiles),
                static_cast<unsigned long long>(d_passes)
            );
            log_init(dbuf);
        }
    }
    if (r3d_ctx.active) {
        g_render3d_cache.post_pass(
            r3d_ctx, g_cfg.composite_cache_lz4,
            &g_fast_canvas_pool, g_cfg.parallel_for_threads,
            g_stats, g_cfg.enable_stats
        );
    }
    --t_in_composite_or_3d;
    return ret;
}

// ============================================================================
// ENGINE 57 DETOUR (v3.5.43, Experimental): Byte-for-Byte Identical .clip Save Turbo
// ============================================================================
static uint8_t* __fastcall detour_pwzlib_deflate_core(
    void*       pwzlib_this,
    const void* src,
    uint32_t    src_len,
    uint32_t*   out_written,
    int32_t     arg5,
    int32_t     be_hdr,
    uint8_t*    dst,
    uint32_t*   io_dst_cap,
    uint8_t*    scratch,
    uint32_t    scratch_len
) {
    if (g_live_enabled.load(std::memory_order_relaxed) && g_cfg_ext.exp_fast_clip_save) {
        return g_clip_save_turbo.deflate_core_hook(
            g_orig_pwzlib_deflate, pwzlib_this, src, src_len, out_written,
            arg5, be_hdr, dst, io_dst_cap, scratch, scratch_len, g_cfg.enable_stats
        );
    }
    return g_orig_pwzlib_deflate(
        pwzlib_this, src, src_len, out_written, arg5, be_hdr, dst, io_dst_cap, scratch, scratch_len
    );
}

static uint64_t __fastcall detour_render3d_preview(
    void*          a1,
    void*          a2,
    void**         dst_off_sp,
    const int32_t* dirty_rect,
    uint64_t       a5,
    uint64_t       a6,
    uint64_t       a7,
    uint64_t       a8
) {
    // v3.5.11 / v3.7.47: Interactive 3D gizmo/camera drag -> invalidate 3D layers cleanly without wiping 2D undo epoch!
    timeline_3d_state().clear_raster_tool_commit();
    timeline_3d_state().bump_3d_only_epoch();
    const bool live_on = g_live_enabled.load(std::memory_order_relaxed);
    GlStateShadowTurbo::update_config(
        live_on && g_cfg.accel_gl_state_shadow,
        live_on && g_cfg.accel_gl_readpixels_flush,
        g_cfg.enable_stats
    );
    if (live_on && g_cfg.accel_gl_state_shadow) {
        GlStateShadowTurbo::on_3d_render_begin();
    }
    return g_orig_render3d_preview(a1, a2, dst_off_sp, dirty_rect, a5, a6, a7, a8);
}

static int32_t __fastcall detour_3d_readback_begin(void* mgr, void* cam_sp) {
    if (g_live_enabled.load(std::memory_order_relaxed)) {
        return g_macro_3d.guard_readback_begin_seh(g_orig_3d_readback_begin, mgr, cam_sp);
    }
    return g_orig_3d_readback_begin(mgr, cam_sp);
}

static void __fastcall detour_3d_resize_fbo_main(void* renderer, void* gl_ctx_sp, void* cam_sp, const int32_t* fbo_size) {
    const bool macro_on = g_live_enabled.load(std::memory_order_relaxed) && g_cfg.accel_3d_macro_tile;
    g_macro_3d.resize_fbo_guarded_seh(g_orig_3d_resize_fbo_main, renderer, gl_ctx_sp, cam_sp, fbo_size, macro_on);
}

static void __fastcall detour_3d_resize_fbo_simple(void* renderer, void* gl_ctx_sp, void* cam_sp, const int32_t* fbo_size) {
    const bool macro_on = g_live_enabled.load(std::memory_order_relaxed) && g_cfg.accel_3d_macro_tile;
    g_macro_3d.resize_fbo_guarded_seh(g_orig_3d_resize_fbo_simple, renderer, gl_ctx_sp, cam_sp, fbo_size, macro_on);
}

static void __fastcall detour_tile_iter_init(
    void*          iter,
    void*          offscreen,
    const int32_t* rect,
    int32_t        clamp_to_rect
) {
    g_orig_tile_iter_init(iter, offscreen, rect, clamp_to_rect);
    if (MacroTile3DRenderer::tl_scope_.armed) {
        g_macro_3d.on_tile_iter_init_seh(
            iter, offscreen, g_cfg.macro_tile_3d_max_dim, g_stats, g_cfg.enable_stats
        );
    }
}

// ============================================================================
// ENGINES 39-42 DETOURS (v3.5.1): Multi-Core Canvas Clear/Composite/Fill + Fast Overlay DrawPixel
// ============================================================================
static inline uint32_t interactive_canvas_threads() noexcept {
    static const uint32_t s_cap = []() noexcept {
        const uint32_t p = detect_physical_core_count();
        return (p > 2u) ? (p - 1u) : p;
    }();
    const uint32_t cfg_t = g_cfg.parallel_for_threads;
    return (cfg_t > s_cap) ? s_cap : cfg_t;
}

static int32_t __fastcall detour_pwoff_clear_rect(void* offscreen, const int32_t* rect, int32_t use_default_alpha) {
    ScopedRbSubTimer rb_sub(&tl_rf.clear_ticks);
    ScopedCanvasViewportOp vp_guard;
    const bool is_ui_tid = (GetCurrentThreadId() == g_canvas_blit_tid.load(std::memory_order_relaxed));
    if (tl_gpu_vp.active && is_ui_tid && offscreen && rect && offscreen != tl_gpu_vp.window_off) {
        const int32_t vp_w = tl_gpu_vp.clip_x1 - tl_gpu_vp.clip_x0;
        const int32_t vp_h = tl_gpu_vp.clip_y1 - tl_gpu_vp.clip_y0;
        // Bug H: only skip ClearRect on offscreens confirmed as viewport overlays (composited onto window_off)!
        const bool known_ov = gpu_vp_ov_list_contains(g_gpu_vp_known_ov_offs, g_gpu_vp_known_ov_cnt, offscreen);
        // Check the OFFSCREEN's own dimensions (not dirty rect, which shrinks below vp/2 when zoomed out!)
        const int32_t ow = *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(offscreen) + 0x60);
        const int32_t oh = *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(offscreen) + 0x64);
        if (known_ov && ow >= (vp_w - 64) && oh >= (vp_h - 64) && ow <= 8192 && oh <= 8192) {
            const bool already_registered = (tl_gpu_vp.find_overlay_slot(offscreen) >= 0);
            if (tl_gpu_vp.add_overlay_slot(offscreen) >= 0) {
                if (already_registered) {
                    g_d3d11_presenter.purge_gpu_overlay_slot(offscreen);
                }
                // Record for full-bounds clear on settle so m_prev_drawn_bbox never leaves stale Frame-0 pixels!
                gpu_vp_ov_list_add_lru(g_gpu_vp_dirty_ov_offs, g_gpu_vp_dirty_ov_cnt, kGpuVpDirtyOvCap, offscreen);
                g_gpu_vp_ov_clrs.fetch_add(1, std::memory_order_relaxed);
                return 1; // Engine 72v2: Skip CPU overlay clear — GPU renders guide lines/rects directly!
            }
        }
    }
    int32_t expanded_rc[4]{};
    const int32_t* eff_rect = rect;
    if (!tl_gpu_vp.active && is_ui_tid && offscreen && rect && g_gpu_vp_dirty_ov_cnt > 0u) {
        for (uint32_t i = 0; i < g_gpu_vp_dirty_ov_cnt; ++i) {
            if (g_gpu_vp_dirty_ov_offs[i] == offscreen) {
                g_gpu_vp_dirty_ov_offs[i] = g_gpu_vp_dirty_ov_offs[--g_gpu_vp_dirty_ov_cnt];
                const int32_t ow = *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(offscreen) + 0x60);
                const int32_t oh = *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(offscreen) + 0x64);
                if (ow > 0 && oh > 0 && ow <= 8192 && oh <= 8192) {
                    expanded_rc[0] = 0; expanded_rc[1] = 0; expanded_rc[2] = ow; expanded_rc[3] = oh;
                    eff_rect = expanded_rc;
                }
                break;
            }
        }
    }
    if (g_live_enabled.load(std::memory_order_relaxed) && g_cfg.accel_clear_rect_mt) {
        const bool active_stroke = g_cfg_ext.exp_brush_draw_turbo &&
            timeline_3d_state().is_active_brush_stroke(1500ULL);
        return g_canvas_mt.clear_rect_mt(
            g_orig_pwoff_clear_rect, offscreen, eff_rect, use_default_alpha,
            g_fast_canvas_pool, interactive_canvas_threads(), g_stats, g_cfg.enable_stats, active_stroke
        );
    }
    return g_orig_pwoff_clear_rect(offscreen, eff_rect, use_default_alpha);
}

static void __fastcall detour_draw_overlay_pixel(
    void*          tile_acc,
    int32_t        x,
    int32_t        y,
    int32_t        thickness,
    int32_t        step_x,
    int32_t        step_y,
    const int32_t* clip_rc,
    const uint8_t* rgb_color,
    const uint8_t* alpha_color,
    int32_t        use_alpha_blend
) {
    ScopedRbSubTimer rb_sub(&tl_rf.overlay_ticks, &tl_rf.overlay_calls);
    ScopedPureUiOverlayOp vp_guard;
    if ((tl_gpu_vp.active || tl_in_gpu_vp_cpu_frame) && tile_acc &&
        GetCurrentThreadId() == g_canvas_blit_tid.load(std::memory_order_relaxed)) {
        void* tgt = *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(tile_acc) + 0x08);
        if (tl_in_gpu_vp_cpu_frame &&
            x >= tl_gpu_vp_cpu_clip[0] && x < tl_gpu_vp_cpu_clip[2] &&
            y >= tl_gpu_vp_cpu_clip[1] && y < tl_gpu_vp_cpu_clip[3]) {
            tl_gpu_vp_unsupported_seen = true;
        } else if (tl_gpu_vp.active &&
                   ((tgt == tl_gpu_vp.window_off && x >= tl_gpu_vp.clip_x0 && x < tl_gpu_vp.clip_x1 &&
                     y >= tl_gpu_vp.clip_y0 && y < tl_gpu_vp.clip_y1) ||
                    (tl_gpu_vp.find_overlay_slot(tgt) >= 0))) {
            g_gpu_vp_prev_unsupported.store(true, std::memory_order_release);
            if (rgb_color && alpha_color) {
                g_d3d11_presenter.record_gpu_overlay_line(
                    static_cast<float>(x), static_cast<float>(y),
                    static_cast<float>(x), static_cast<float>(y),
                    clip_rc, thickness,
                    rgb_color[3], rgb_color[7], rgb_color[11], alpha_color[3], tgt);
            }
            return;
        }
    }
    if (g_live_enabled.load(std::memory_order_relaxed) && g_cfg.accel_overlay_pixel_fast) {
        g_canvas_mt.draw_overlay_pixel_fast(
            g_orig_draw_overlay_px, tile_acc, x, y, thickness, step_x, step_y,
            clip_rc, rgb_color, alpha_color, use_alpha_blend,
            g_stats, g_cfg.enable_stats
        );
        return;
    }
    g_orig_draw_overlay_px(tile_acc, x, y, thickness, step_x, step_y, clip_rc, rgb_color, alpha_color, use_alpha_blend);
}

static int32_t __fastcall detour_pwoff_composite_rect(
    void*       dst_off,
    int32_t     dst_x,
    int32_t     dst_y,
    int32_t     w,
    int32_t     h,
    void*       src_off,
    int32_t     src_x,
    int32_t     src_y,
    int32_t     blend_mode,
    int32_t     opacity,
    int32_t     flags,
    int32_t     use_color,
    const void* color_ptr,
    int32_t     use_mask,
    const void* mask_ptr
) {
    ScopedRbSubTimer rb_sub(&tl_rf.comprect_ticks);
    ScopedCanvasViewportOp vp_guard;
    // Feature 3/14 (Smart Fill): upgrade Normal (0) -> native Behind (29 = Destination-Over)
    // during transparent-seed Smart Fill commits so fills sit cleanly BEHIND anti-aliased lineart
    // on the same layer (zero overpainting of solid lines, zero white halo!) and identically on empty layers below!
    if (blend_mode == 0 && flags == 0 && use_color != 0 && g_smart_fill.should_use_behind_blend()) {
        blend_mode = 29;
    }
    const bool is_ui_tid_cmp = (GetCurrentThreadId() == g_canvas_blit_tid.load(std::memory_order_relaxed));
    if (is_ui_tid_cmp && dst_off && src_off && src_off != dst_off &&
        blend_mode == 0 && use_color == 0 && use_mask == 0) {
        void* const win_off_ref = tl_gpu_vp.active
            ? tl_gpu_vp.window_off
            : g_last_window_backing_off.load(std::memory_order_relaxed);
        if (win_off_ref && dst_off == win_off_ref && src_off != tl_gpu_vp.src_lvl0_off) {
            const auto* sb = reinterpret_cast<const uint8_t*>(src_off);
            const int32_t s_abpp = *reinterpret_cast<const int32_t*>(sb + 0x9C);
            const int32_t s_rbpp = *reinterpret_cast<const int32_t*>(sb + 0xA0);
            if (s_abpp == 1 && s_rbpp == 4) {
                gpu_vp_ov_list_add_lru(g_gpu_vp_known_ov_offs, g_gpu_vp_known_ov_cnt, kGpuVpDirtyOvCap, src_off);
            }
        }
    }
    if (tl_gpu_vp.active && dst_off == tl_gpu_vp.window_off &&
        blend_mode == 0 && use_color == 0 && use_mask == 0 && is_ui_tid_cmp) {
        const int32_t sidx = tl_gpu_vp.find_overlay_slot(src_off);
        if (sidx >= 0) {
            auto& slot = tl_gpu_vp.overlay_slots[sidx];
            slot.dx = dst_x - src_x;
            slot.dy = dst_y - src_y;
            slot.opacity = static_cast<uint8_t>((opacity <= 0) ? 0 : ((opacity >= 256) ? 255 : ((opacity * 255 + 128) >> 8)));
            // Use full canvas viewport clip when committing a full-viewport guide overlay slot so a
            // partial dirty-rect CompositeRect never culls perspective ruler lines outside the dirty box!
            int32_t cx0 = dst_x, cy0 = dst_y, cx1 = dst_x + w, cy1 = dst_y + h;
            if (tl_gpu_vp.clip_x1 > tl_gpu_vp.clip_x0 && tl_gpu_vp.clip_y1 > tl_gpu_vp.clip_y0) {
                cx0 = std::min<int32_t>(cx0, tl_gpu_vp.clip_x0);
                cy0 = std::min<int32_t>(cy0, tl_gpu_vp.clip_y0);
                cx1 = std::max<int32_t>(cx1, tl_gpu_vp.clip_x1);
                cy1 = std::max<int32_t>(cy1, tl_gpu_vp.clip_y1);
            }
            // Bug J (Issue #113): Bake & commit this pass onto window_off immediately so reusing src_off
            // in a second ClearRect -> Draw -> CompositeRect pass in the same frame preserves Pass 1's lines & opacity!
            g_d3d11_presenter.commit_gpu_overlay_slot(
                src_off, dst_x - src_x, dst_y - src_y,
                cx0, cy0, cx1, cy1,
                opacity, tl_gpu_vp.window_off);
            slot.composited = false;
            g_gpu_vp_ov_cmps.fetch_add(1, std::memory_order_relaxed);
            return 1; // Engine 72v2: Skip CPU overlay composite — GPU renders captured guide lines directly!
        }
    }
    if (g_live_enabled.load(std::memory_order_relaxed) && g_cfg.accel_composite_rect_mt) {
        const bool active_stroke = g_cfg_ext.exp_brush_draw_turbo &&
            timeline_3d_state().is_active_brush_stroke(1500ULL);
        return g_canvas_mt.composite_rect_mt(
            g_orig_pwoff_comp_rect, dst_off, dst_x, dst_y, w, h, src_off, src_x, src_y,
            blend_mode, opacity, flags, use_color, color_ptr, use_mask, mask_ptr,
            g_fast_canvas_pool, interactive_canvas_threads(), g_stats, g_cfg.enable_stats, active_stroke
        );
    }
    return g_orig_pwoff_comp_rect(dst_off, dst_x, dst_y, w, h, src_off, src_x, src_y,
                                  blend_mode, opacity, flags, use_color, color_ptr, use_mask, mask_ptr);
}

static int32_t __fastcall detour_pwoff_fill_rect(
    void*          offscreen,
    const int32_t* rect,
    const void*    rgb_color,
    const void*    alpha_color
) {
    ScopedRbSubTimer rb_sub(&tl_rf.fill_ticks);
    ScopedCanvasViewportOp vp_guard;
    if (tl_gpu_vp.active && offscreen && rect && rgb_color && alpha_color &&
        GetCurrentThreadId() == g_canvas_blit_tid.load(std::memory_order_relaxed)) {
        const bool is_ov_slot = (tl_gpu_vp.find_overlay_slot(offscreen) >= 0);
        const bool is_win_in_clip = (offscreen == tl_gpu_vp.window_off &&
            rect[0] >= tl_gpu_vp.clip_x0 && rect[1] >= tl_gpu_vp.clip_y0 &&
            rect[2] <= tl_gpu_vp.clip_x1 && rect[3] <= tl_gpu_vp.clip_y1);
        if (is_ov_slot || is_win_in_clip) {
            const auto* rc_rgb = reinterpret_cast<const uint8_t*>(rgb_color);
            const auto* rc_alp = reinterpret_cast<const uint8_t*>(alpha_color);
            if (g_d3d11_presenter.record_gpu_overlay_rect(
                    rect[0], rect[1], rect[2], rect[3],
                    rc_rgb[3], rc_rgb[7], rc_rgb[11], rc_alp[3], offscreen)) {
                g_gpu_vp_ov_fills.fetch_add(1, std::memory_order_relaxed);
                return 1; // Engine 72v2: GPU renders guide filled rect directly!
            }
        }
    }
    if (!tl_gpu_vp.active && offscreen && rect &&
        g_gpu_vp_window_off_stale.load(std::memory_order_relaxed) &&
        offscreen == g_gpu_vp_stale_win_off &&
        GetCurrentThreadId() == g_canvas_blit_tid.load(std::memory_order_relaxed)) {
        if (rect[0] <= g_gpu_vp_stale_clip_rc.left + 2 &&
            rect[1] <= g_gpu_vp_stale_clip_rc.top + 2 &&
            rect[2] >= g_gpu_vp_stale_clip_rc.right - 2 &&
            rect[3] >= g_gpu_vp_stale_clip_rc.bottom - 2) {
            // CSP explicitly wiped/refilled the full viewport in window_off (e.g. closed last tab)
            g_gpu_vp_window_off_stale.store(false, std::memory_order_release);
        }
    }
    if (g_live_enabled.load(std::memory_order_relaxed) && g_cfg.accel_fill_rect_mt) {
        const bool active_stroke = g_cfg_ext.exp_brush_draw_turbo &&
            timeline_3d_state().is_active_brush_stroke(1500ULL);
        return g_canvas_mt.fill_rect_mt(
            g_orig_pwoff_fill_rect, offscreen, rect, rgb_color, alpha_color,
            g_fast_canvas_pool, interactive_canvas_threads(), g_stats, g_cfg.enable_stats, active_stroke
        );
    }
    return g_orig_pwoff_fill_rect(offscreen, rect, rgb_color, alpha_color);
}

static int32_t __fastcall detour_prop_bag_get_int32(const void* bag, int32_t key, int32_t* out_val) {
    if (g_live_enabled.load(std::memory_order_relaxed) && g_cfg.accel_prop_bag_int_fast) {
        return g_canvas_mt.prop_bag_get_int32_fast(
            g_orig_prop_bag_int, bag, key, out_val, g_stats, g_cfg.enable_stats
        );
    }
    return g_orig_prop_bag_int(bag, key, out_val);
}

// ============================================================================
// ENGINE 73 (v3.7.43, Experimental): PWCanvasGuideObjectView Structural
// Guide-Layer Filter Cache Detours (PWLayerIter::Next + 4 Guide Draw methods)
// ============================================================================
static int32_t __fastcall detour_layer_iter_next(void* iter, GuideBoostSharedPtr* out_sp) {
    const bool active =
        tl_guide_scope.kind != GuideKind::None &&
        g_live_enabled.load(std::memory_order_relaxed) &&
        g_cfg_ext.exp_guide_layer_cache &&
        GetCurrentThreadId() == g_canvas_blit_tid.load(std::memory_order_relaxed);
    if (active) {
        return g_guide_layer_cache.on_layer_iter_next(
            tl_guide_scope, g_orig_layer_iter_next, iter, out_sp,
            &detour_prop_bag_get_int32, true
        );
    }
    return g_orig_layer_iter_next(iter, out_sp);
}

static void* __fastcall run_guide_draw_scoped(
    GuideKind kind, PWGuideDrawFn orig_fn,
    void* self, void* out_rect, void* canvas_sp, void* offscreen_ctx
) {
    if (g_live_enabled.load(std::memory_order_relaxed) &&
        g_cfg_ext.exp_guide_layer_cache &&
        tl_guide_scope.kind == GuideKind::None &&
        GetCurrentThreadId() == g_canvas_blit_tid.load(std::memory_order_relaxed)) {
        g_guide_layer_cache.begin_guide(tl_guide_scope, kind);
        void* ret = orig_fn(self, out_rect, canvas_sp, offscreen_ctx);
        g_guide_layer_cache.end_guide(tl_guide_scope);
        return ret;
    }
    return orig_fn(self, out_rect, canvas_sp, offscreen_ctx);
}

static void* __fastcall detour_guide_anim_frame_draw(void* self, void* out_rect, void* canvas_sp, void* off_ctx) {
    return run_guide_draw_scoped(GuideKind::AnimFrame, g_orig_guide_anim_frame_draw, self, out_rect, canvas_sp, off_ctx);
}
static void* __fastcall detour_guide_frame_line_draw(void* self, void* out_rect, void* canvas_sp, void* off_ctx) {
    return run_guide_draw_scoped(GuideKind::FrameLine, g_orig_guide_frame_line_draw, self, out_rect, canvas_sp, off_ctx);
}
static void* __fastcall detour_guide_2d_cam_draw(void* self, void* out_rect, void* canvas_sp, void* off_ctx) {
    return run_guide_draw_scoped(GuideKind::Camera2D, g_orig_guide_2d_cam_draw, self, out_rect, canvas_sp, off_ctx);
}
static void* __fastcall detour_guide_ruler_draw(void* self, void* out_rect, void* canvas_sp, void* off_ctx) {
    return run_guide_draw_scoped(GuideKind::Ruler, g_orig_guide_ruler_draw, self, out_rect, canvas_sp, off_ctx);
}
static void* __fastcall detour_guide_anim_locus_draw(void* self, void* out_rect, void* canvas_sp, void* off_ctx) {
    return run_guide_draw_scoped(GuideKind::AnimLocus, g_orig_guide_anim_locus_draw, self, out_rect, canvas_sp, off_ctx);
}

// Bug K (Issue #113): During GPU pan/zoom, we skip ClearRect/DrawLine onto PWCanvasGuideObjectView's
// cached overlay offscreen(s) ([self+0x240] and per-slot [slot+0x30] in [self+0x278]), while CSP
// still zeros m_dirty_rect ([self+0x264..+0x270]). On settle, PWCanvasGuideObjectView::Draw sees an
// empty m_dirty_rect and composites the stale pre-pan overlay offscreen! Force full m_prev_drawn_bbox
// and m_dirty_rect on settle so CSP clears & redraws all guides at the settled camera transform.
static void e82_sync_guide_view_dirty_seh(void* self, bool gpu_vp_active) noexcept {
    if (!self) return;
    if (!gpu_vp_active && g_gpu_vp_dirty_ov_cnt == 0u) return;
    __try {
        auto* const b = reinterpret_cast<uint8_t*>(self);
        void* const base_off = *reinterpret_cast<void* const*>(b + 0x240);
        if (!base_off) return;
        const int32_t ow = *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(base_off) + 0x60);
        const int32_t oh = *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(base_off) + 0x64);
        if (ow <= 0 || oh <= 0 || ow > 8192 || oh > 8192) return;

        // During active GPU VP, pre-register PWCanvasGuideObjectView's own base_off and per-slot
        // RGBA offscreens ([slot+0x30]) BEFORE ClearRect runs so first-frame and cloned (0x143451450)
        // guide offscreens never miss GPU capture!
        if (gpu_vp_active) {
            const auto* bb = reinterpret_cast<const uint8_t*>(base_off);
            if (*reinterpret_cast<const int32_t*>(bb + 0x9C) == 1 &&
                *reinterpret_cast<const int32_t*>(bb + 0xA0) == 4) {
                gpu_vp_ov_list_add_lru(g_gpu_vp_known_ov_offs, g_gpu_vp_known_ov_cnt, kGpuVpDirtyOvCap, base_off);
            }
        }

        bool match_dirty = gpu_vp_ov_list_contains(g_gpu_vp_dirty_ov_offs, g_gpu_vp_dirty_ov_cnt, base_off);
        bool match_known = gpu_vp_ov_list_contains(g_gpu_vp_known_ov_offs, g_gpu_vp_known_ov_cnt, base_off);
        const uint8_t* const vec_beg = *reinterpret_cast<const uint8_t* const*>(b + 0x278);
        const uint8_t* const vec_end = *reinterpret_cast<const uint8_t* const*>(b + 0x280);
        if (vec_beg && vec_end > vec_beg) {
            const uintptr_t bytes = static_cast<uintptr_t>(vec_end - vec_beg);
            if ((bytes & 0x3Fu) == 0u && bytes <= 64u * 0x40u) {
                const size_t n_slots = static_cast<size_t>(bytes >> 6);
                for (size_t i = 0u; i < n_slots; ++i) {
                    void* const slot_off = *reinterpret_cast<void* const*>(vec_beg + i * 0x40u + 0x30u);
                    if (!slot_off) continue;
                    if (gpu_vp_active) {
                        const auto* sb = reinterpret_cast<const uint8_t*>(slot_off);
                        if (*reinterpret_cast<const int32_t*>(sb + 0x9C) == 1 &&
                            *reinterpret_cast<const int32_t*>(sb + 0xA0) == 4) {
                            gpu_vp_ov_list_add_lru(g_gpu_vp_known_ov_offs, g_gpu_vp_known_ov_cnt, kGpuVpDirtyOvCap, slot_off);
                        }
                    }
                    if (!match_dirty && gpu_vp_ov_list_contains(g_gpu_vp_dirty_ov_offs, g_gpu_vp_dirty_ov_cnt, slot_off)) match_dirty = true;
                    if (!match_known && gpu_vp_ov_list_contains(g_gpu_vp_known_ov_offs, g_gpu_vp_known_ov_cnt, slot_off)) match_known = true;
                }
            }
        }

        auto* const prev_rc  = reinterpret_cast<int32_t*>(b + 0x254);
        auto* const dirty_rc = reinterpret_cast<int32_t*>(b + 0x264);
        const auto fix = compute_guide_view_dirty_fixup_full(gpu_vp_active, prev_rc, dirty_rc, ow, oh, match_dirty, match_known);
        if (fix.set_prev_full) {
            prev_rc[0] = 0; prev_rc[1] = 0; prev_rc[2] = ow; prev_rc[3] = oh;
        }
        if (fix.set_dirty_full) {
            dirty_rc[0] = 0; dirty_rc[1] = 0; dirty_rc[2] = ow; dirty_rc[3] = oh;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

static void __fastcall detour_guide_view_draw(void* self, void* paint_dc) {
    if (self && GetCurrentThreadId() == g_canvas_blit_tid.load(std::memory_order_relaxed)) {
        e82_sync_guide_view_dirty_seh(self, tl_gpu_vp.active);
    }
    g_orig_guide_view_draw(self, paint_dc);
}

// Engine 74 (v3.7.45, Experimental): High-Frequency Stylus Input Uncapper (0x141B7EB20)
static int32_t __fastcall detour_input_stabilizer_push(
    void*         self,
    int32_t*      inout_ev_type,
    const double* in_xy,
    double        pressure,
    int64_t       timestamp_ms,
    int32_t       arg6_stab_flag,
    int32_t       enable_throttle,
    int64_t       min_interval_ms,
    int32_t       is_bypass,
    void*         out_smoothed
) {
    static const uint64_t s_e74_freq = []() noexcept {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return (f.QuadPart > 0) ? static_cast<uint64_t>(f.QuadPart) : 10000000ULL;
    }();
    const bool live_on = g_live_enabled.load(std::memory_order_relaxed);
    const bool active  = live_on && g_cfg_ext.exp_brush_draw_turbo;
    if (is_bypass == 0 &&
        shift_line_pressure_engine().should_bypass_stabilizer_for_deferred_move(
            inout_ev_type, pressure, arg6_stab_flag, enable_throttle, out_smoothed,
            live_on && g_cfg_ext.exp_shift_line_pressure)) {
        is_bypass = 1;
    }
    return g_stylus_uncapper.process_push(
        g_orig_input_stab_push,
        self, inout_ev_type, in_xy, pressure,
        timestamp_ms, arg6_stab_flag, enable_throttle, min_interval_ms, is_bypass, out_smoothed,
        active, rb_qpc_now(), s_e74_freq,
        g_last_wt_dispatch_cpu_us.load(std::memory_order_relaxed)
    );
}

// ============================================================================
// ENGINE 76 (v3.7.46, Experimental / Brush & Input Turbo):
//   LayerPropSet::Contains (0x25A6F50) & CollectTree (0x25AA1E0)
// ============================================================================
static int32_t __fastcall detour_layer_propset_contains(const void* self, LayerSharedPtrByVal* layer_sp) {
    if (g_live_enabled.load(std::memory_order_relaxed) &&
        g_cfg_ext.exp_brush_draw_turbo &&
        g_orig_prop_bag_int && self && layer_sp) {
        return g_layer_propset_fast.contains_prop2e_fast(self, layer_sp, &detour_prop_bag_get_int32);
    }
    return g_orig_layer_propset_contains(self, layer_sp);
}

static void __fastcall detour_layer_propset_collect(const void* self, LayerSharedPtrByVal* layer_sp, void* out_vec) {
    if (g_live_enabled.load(std::memory_order_relaxed) &&
        g_cfg_ext.exp_brush_draw_turbo) {
        auto fn_vis  = g_sym_table.helper_fn<LayerPropSetFastLookup::LayerIsVisibleFn>("PWLayer::IsEffectiveVisible");
        auto fn_push = g_sym_table.helper_fn<LayerPropSetFastLookup::VecPushBackSlowFn>("VecSharedPtr::PushBackSlow");
        if (fn_vis && fn_push) {
            const uint64_t collect_epoch =
                g_guide_layer_cache.current_epoch() ^
                (timeline_3d_state().last_seen_frame_bits.load(std::memory_order_relaxed) * 0x9E3779B97F4A7C15ULL) ^
                (timeline_3d_state().playback_frame_bits.load(std::memory_order_relaxed) * 0xBF58476D1CE4E5B9ULL);
            g_layer_propset_fast.collect_tree_cached(
                g_orig_layer_propset_collect, fn_vis, fn_push, collect_epoch,
                self, layer_sp, out_vec);
            return;
        }
        if (g_layer_propset_fast.try_skip_empty_tree_walk(self, layer_sp)) {
            return;
        }
    }
    g_orig_layer_propset_collect(self, layer_sp, out_vec);
}

static int32_t __fastcall detour_pwoff_copy_rect_simple(
    void*    dst_off,
    int32_t  dst_x,
    int32_t  dst_y,
    int32_t  w,
    int32_t  h,
    void*    src_off,
    int32_t  src_x,
    int32_t  src_y,
    uint32_t copy_flags
) {
    ScopedRbSubTimer rb_sub(&tl_rf.copy_ticks);
    ScopedCanvasViewportOp vp_guard;
    if (g_live_enabled.load(std::memory_order_relaxed) && g_cfg.accel_copy_rect_mt) {
        const bool active_stroke = g_cfg_ext.exp_brush_draw_turbo &&
            timeline_3d_state().is_active_brush_stroke(1500ULL);
        return g_canvas_mt.copy_rect_simple_mt(
            g_orig_pwoff_copy_rect, dst_off, dst_x, dst_y, w, h,
            src_off, src_x, src_y, copy_flags,
            g_fast_canvas_pool, interactive_canvas_threads(), g_stats, g_cfg.enable_stats, active_stroke
        );
    }
    return g_orig_pwoff_copy_rect(dst_off, dst_x, dst_y, w, h, src_off, src_x, src_y, copy_flags);
}

static void __fastcall detour_draw_overlay_line(
    void*          canvas_ctx,
    void*          tile_acc,
    const double*  pt0,
    const double*  pt1,
    const int32_t* clip_rc,
    int32_t        thickness,
    const uint8_t* rgb_color,
    const uint8_t* alpha_color
) {
    ScopedRbSubTimer rb_sub(&tl_rf.overlay_ticks, &tl_rf.overlay_calls);
    ScopedPureUiOverlayOp vp_guard;
    if (tl_gpu_vp.active && canvas_ctx && tile_acc && pt0 && pt1 && clip_rc && rgb_color && alpha_color &&
        *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(canvas_ctx) + 0x128) != nullptr &&
        GetCurrentThreadId() == g_canvas_blit_tid.load(std::memory_order_relaxed)) {
        void* tgt = *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(tile_acc) + 0x08);
        const bool is_ov = (tl_gpu_vp.find_overlay_slot(tgt) >= 0);
        const bool is_win_in_vp = (tgt == tl_gpu_vp.window_off &&
            clip_rc[0] >= tl_gpu_vp.clip_x0 && clip_rc[1] >= tl_gpu_vp.clip_y0 &&
            clip_rc[2] <= tl_gpu_vp.clip_x1 && clip_rc[3] <= tl_gpu_vp.clip_y1);
        if (is_ov || is_win_in_vp) {
            if (g_d3d11_presenter.record_gpu_overlay_line(
                    static_cast<float>(pt0[0]), static_cast<float>(pt0[1]),
                    static_cast<float>(pt1[0]), static_cast<float>(pt1[1]),
                    clip_rc, thickness,
                    rgb_color[3], rgb_color[7], rgb_color[11], alpha_color[3], tgt)) {
                g_gpu_vp_ov_lns.fetch_add(1, std::memory_order_relaxed);
                return;
            }
        } else if (tgt && tgt != tl_gpu_vp.window_off) {
            g_gpu_vp_ov_miss_lns.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (g_live_enabled.load(std::memory_order_relaxed) && g_cfg.accel_overlay_line_fast) {
        g_canvas_mt.draw_overlay_line_fast(
            g_orig_draw_overlay_line, canvas_ctx, tile_acc, pt0, pt1,
            clip_rc, thickness, rgb_color, alpha_color, g_stats, g_cfg.enable_stats
        );
        return;
    }
    g_orig_draw_overlay_line(canvas_ctx, tile_acc, pt0, pt1, clip_rc, thickness, rgb_color, alpha_color);
}

static void __fastcall detour_draw_overlay_int_line(
    void*          canvas_ctx,
    void*          tile_acc,
    uint64_t       pt0_xy,
    uint64_t       pt1_xy,
    const int32_t* clip_rc,
    int32_t        thickness,
    const uint8_t* rgb_color,
    const uint8_t* alpha_color
) {
    ScopedRbSubTimer rb_sub(&tl_rf.overlay_ticks, &tl_rf.overlay_calls);
    ScopedPureUiOverlayOp vp_guard;
    if (tl_gpu_vp.active && canvas_ctx && tile_acc && clip_rc && rgb_color && alpha_color &&
        *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(canvas_ctx) + 0x128) != nullptr &&
        GetCurrentThreadId() == g_canvas_blit_tid.load(std::memory_order_relaxed)) {
        void* tgt = *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(tile_acc) + 0x08);
        const bool is_ov = (tl_gpu_vp.find_overlay_slot(tgt) >= 0);
        const bool is_win_in_vp = (tgt == tl_gpu_vp.window_off &&
            clip_rc[0] >= tl_gpu_vp.clip_x0 && clip_rc[1] >= tl_gpu_vp.clip_y0 &&
            clip_rc[2] <= tl_gpu_vp.clip_x1 && clip_rc[3] <= tl_gpu_vp.clip_y1);
        if (is_ov || is_win_in_vp) {
            const int32_t x0 = static_cast<int32_t>(pt0_xy & 0xFFFFFFFFULL);
            const int32_t y0 = static_cast<int32_t>(pt0_xy >> 32);
            const int32_t x1 = static_cast<int32_t>(pt1_xy & 0xFFFFFFFFULL);
            const int32_t y1 = static_cast<int32_t>(pt1_xy >> 32);
            if (g_d3d11_presenter.record_gpu_overlay_line(
                    static_cast<float>(x0), static_cast<float>(y0),
                    static_cast<float>(x1), static_cast<float>(y1),
                    clip_rc, thickness,
                    rgb_color[3], rgb_color[7], rgb_color[11], alpha_color[3], tgt)) {
                g_gpu_vp_ov_lns.fetch_add(1, std::memory_order_relaxed);
                return;
            }
        }
    }
    if (g_live_enabled.load(std::memory_order_relaxed) && g_cfg.accel_overlay_line_fast) {
        g_canvas_mt.draw_overlay_int_line_fast(
            g_orig_draw_overlay_int_line, canvas_ctx, tile_acc, pt0_xy, pt1_xy,
            clip_rc, thickness, rgb_color, alpha_color, g_stats, g_cfg.enable_stats
        );
        return;
    }
    g_orig_draw_overlay_int_line(canvas_ctx, tile_acc, pt0_xy, pt1_xy, clip_rc, thickness, rgb_color, alpha_color);
}

// ============================================================================
// ENGINE 72v2 DETOUR (v3.7.52, Experimental / D3D11 Hardware GPU Direct Viewport):
//   CanvasViewRenderer::Paint (0x142508AE0) -> Sub-ms (<0.35ms) Pan / Zoom / Rotate!
// ============================================================================
static bool try_prepare_gpu_vp_frame_seh(
    void*                   self,
    void*                   canvas_dc,
    const int32_t*          dirty_cli_rect,
    uint64_t                cur_gen,
    void*                   win_off,
    GpuViewportFrameParams& out_p,
    void*&                  out_lvl_off,
    void*&                  out_lvl_ctrl,
    D3D11FlipRect&          out_vis_rc,
    bool&                   out_csp_vis_clean
) noexcept {
    out_lvl_off = nullptr;
    out_lvl_ctrl = nullptr;
    out_vis_rc = D3D11FlipRect{};
    out_csp_vis_clean = false;
    using ComputeViewRcFn  = void*(__fastcall*)(void* s, int32_t* out_rc, void* dc, const int32_t* dirty);
    using ViewToCliRcFn    = void*(__fastcall*)(void* s, int32_t* out_rc, void* dc, const int32_t* view_rc);
    using GetMipLevelFn    = BoostSharedPtr*(__fastcall*)(void* mc, BoostSharedPtr* out_sp, int32_t level);
    using GetDcOriginFn    = void*(__fastcall*)(void* dst_dc, int32_t* out_pt2);
    using GetDcClipFn      = void*(__fastcall*)(void* dst_dc, int32_t* out_rc4);
    using GetDpiScaleFn    = double(__fastcall*)(void* dst_dc);
    auto fn_comp_vr  = g_sym_table.helper_fn<ComputeViewRcFn>("CanvasViewRenderer::ComputeViewRect");
    auto fn_v2c_rc   = g_sym_table.helper_fn<ViewToCliRcFn>("CanvasViewRenderer::ViewToClientRect");
    auto fn_get_lvl  = g_sym_table.helper_fn<GetMipLevelFn>("CanvasMipChain::GetLevel");
    if (!fn_comp_vr || !fn_v2c_rc || !fn_get_lvl) { g_gpu_vp_rej_mask.fetch_or(1u << 4, std::memory_order_relaxed); return false; }

    __try {
        const auto* r = reinterpret_cast<const uint8_t*>(self);
        const auto* dc = reinterpret_cast<const uint8_t*>(canvas_dc);
        void* dst_dc = *reinterpret_cast<void* const*>(dc);
        // Verified at 0x1425085AD: [r+0x132C]!=0 selects color-proof mip chain [r+0x38], else primary [r+0x28]!
        const int32_t use_alt_mip = *reinterpret_cast<const int32_t*>(r + 0x132C);
        void* mip_chain  = *reinterpret_cast<void* const*>(r + (use_alt_mip ? 0x38 : 0x28));
        void* view_cache = *reinterpret_cast<void* const*>(r + 0x1348);
        if (!dst_dc || !mip_chain || !view_cache) { g_gpu_vp_rej_mask.fetch_or(1u << 5, std::memory_order_relaxed); return false; }
        // Verified at 0x141B0BDF0: [dst_dc+0x128] is the target PWOffscreen*; require main window backing offscreen!
        void* dc_tgt_off = *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(dst_dc) + 0x128);
        if (!dc_tgt_off || (win_off && dc_tgt_off != win_off)) { g_gpu_vp_rej_mask.fetch_or(1u << 5, std::memory_order_relaxed); return false; }
        if (*reinterpret_cast<const int32_t*>(r + 0x1330) != 0) { g_gpu_vp_rej_mask.fetch_or(1u << 6, std::memory_order_relaxed); return false; } // blank-white mode
        // Verified at 0x142508D53/0x142508DDB: +0x13D0 post-pass only runs when [r+0x13CC] != 0!
        if (*reinterpret_cast<const uint8_t*>(r + 0x13D0) != 0 &&
            *reinterpret_cast<const int32_t*>(r + 0x13CC) != 0) {
            g_gpu_vp_rej_mask.fetch_or(1u << 7, std::memory_order_relaxed);
            return false;
        }

        // Verified at 0x141B0BE47..0x141B0BF06:
        //   vtbl[+0x10](dst_dc, &dc_org[2])  = widget->window_off origin offset (e.g. +530, +116)
        //   vtbl[+0x20](dst_dc, &dc_clip[4]) = widget-local clip rect
        //   vtbl[+0x28](dst_dc)              = DPI scale
        void** vtbl = *reinterpret_cast<void***>(dst_dc);
        int32_t dc_org[2]{ 0, 0 };
        int32_t dc_clip[4]{ 0, 0, 0, 0 };
        reinterpret_cast<GetDcOriginFn>(vtbl[0x10 / 8])(dst_dc, dc_org);
        reinterpret_cast<GetDcClipFn>(vtbl[0x20 / 8])(dst_dc, dc_clip);

        // Clip dirty_cli_rect against widget rect [canvas_dc + 8] AND dst_dc clip rect (all widget-local!)
        const int32_t* wrc = reinterpret_cast<const int32_t*>(dc + 8);
        int32_t cx0 = (dirty_cli_rect[0] > wrc[0]) ? dirty_cli_rect[0] : wrc[0];
        int32_t cy0 = (dirty_cli_rect[1] > wrc[1]) ? dirty_cli_rect[1] : wrc[1];
        int32_t cx1 = (dirty_cli_rect[2] < wrc[2]) ? dirty_cli_rect[2] : wrc[2];
        int32_t cy1 = (dirty_cli_rect[3] < wrc[3]) ? dirty_cli_rect[3] : wrc[3];
        if (dc_clip[2] > dc_clip[0] && dc_clip[3] > dc_clip[1]) {
            if (dc_clip[0] > cx0) cx0 = dc_clip[0];
            if (dc_clip[1] > cy0) cy0 = dc_clip[1];
            if (dc_clip[2] < cx1) cx1 = dc_clip[2];
            if (dc_clip[3] < cy1) cy1 = dc_clip[3];
        }
        if ((cx1 - cx0) < 400 || (cy1 - cy0) < 300) { g_gpu_vp_rej_mask.fetch_or(1u << 8, std::memory_order_relaxed); return false; } // Main canvas only (never tiny Navigator!)

        // Require exact 1.0 DPI scale
        const double dpi = reinterpret_cast<GetDpiScaleFn>(vtbl[0x28 / 8])(dst_dc);
        g_gpu_vp_last_dpi_x1000.store(static_cast<int32_t>(std::lround(dpi * 1000.0)), std::memory_order_relaxed);
        if (std::fabs(dpi - 1.0) > 1e-4) { g_gpu_vp_rej_mask.fetch_or(1u << 9, std::memory_order_relaxed); return false; }

        // Verified at 0x14250AE6C / 0x14250B3A6 / 0x14250B4EF:
        // CSP composites DIRECTLY into mip_chain->GetLevel(mip_lvl), NOT GetLevel(0) when zoomed out!
        // Binding GetLevel(mip_lvl) with mip_scale = 1.0 matches matrix6 directly and NEVER samples
        // stale Level-0 tiles left behind from earlier zoomed-in edits!
        const int32_t mip_lvl = *reinterpret_cast<const int32_t*>(r + 0x90);
        if (mip_lvl < 0 || mip_lvl > 8) { g_gpu_vp_rej_mask.fetch_or(1u << 10, std::memory_order_relaxed); return false; }

        BoostSharedPtr sp_mip{ nullptr, nullptr };
        fn_get_lvl(mip_chain, &sp_mip, mip_lvl);
        if (!sp_mip.ptr) { g_gpu_vp_rej_mask.fetch_or(1u << 11, std::memory_order_relaxed); return false; }
        out_lvl_off  = sp_mip.ptr;
        out_lvl_ctrl = sp_mip.ctrl;

        const int32_t lw = *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(sp_mip.ptr) + 0x60);
        const int32_t lh = *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(sp_mip.ptr) + 0x64);
        const int32_t bpc = *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(sp_mip.ptr) + 0x9C);
        if (bpc != 1 || lw <= 0 || lh <= 0 || lw > 8192 || lh > 8192) { g_gpu_vp_rej_mask.fetch_or(1u << 12, std::memory_order_relaxed); return false; }

        // Translate widget-local clip rect into exact window_off client coordinates (+dc_org)!
        out_p = GpuViewportFrameParams{};
        out_p.clip_x0      = cx0 + dc_org[0];
        out_p.clip_y0      = cy0 + dc_org[1];
        out_p.clip_x1      = cx1 + dc_org[0];
        out_p.clip_y1      = cy1 + dc_org[1];
        out_p.src_lvl0_off = sp_mip.ptr;
        out_p.lvl0_w       = lw;
        out_p.lvl0_h       = lh;
        out_p.content_gen  = cur_gen;
        out_p.window_off   = dc_tgt_off;

        int32_t view_rc[4]{};
        fn_comp_vr(self, view_rc, canvas_dc, dirty_cli_rect);
        if (view_rc[0] >= view_rc[2] || view_rc[1] >= view_rc[3]) {
            out_p.all_surround = true;
        } else {
            int32_t dst_cli_rc[4]{};
            fn_v2c_rc(self, dst_cli_rc, canvas_dc, view_rc);
            if ((dst_cli_rc[2] - dst_cli_rc[0]) != (view_rc[2] - view_rc[0]) ||
                (dst_cli_rc[3] - dst_cli_rc[1]) != (view_rc[3] - view_rc[1])) {
                g_gpu_vp_rej_mask.fetch_or(1u << 13, std::memory_order_relaxed);
                return false;
            }
            // Exact view-to-window origin: win_x = dst_cli_x + dc_org[0], view_x = dst_cli_x - (dst_cli_rc[0] - view_rc[0])
            out_p.origin_x = (dst_cli_rc[0] - view_rc[0]) + dc_org[0];
            out_p.origin_y = (dst_cli_rc[1] - view_rc[1]) + dc_org[1];
        }
        std::memcpy(out_p.matrix6, r + 0xC8, sizeof(out_p.matrix6));
        out_p.mip_scale       = 1.0; // matrix6 maps directly into GetLevel(mip_lvl) pixel space!
        out_p.zoom_scale      = *reinterpret_cast<const double*>(r + 0x100);
        out_p.checker_sz      = *reinterpret_cast<const int32_t*>(r + 0x108);
        out_p.half_px_center  = *reinterpret_cast<const int32_t*>(r + 0x1374);
        out_p.checker_a_rgb[0] = r[0x10C + 3]; out_p.checker_a_rgb[1] = r[0x10C + 7]; out_p.checker_a_rgb[2] = r[0x10C + 11];
        out_p.checker_b_rgb[0] = r[0x118 + 3]; out_p.checker_b_rgb[1] = r[0x118 + 7]; out_p.checker_b_rgb[2] = r[0x118 + 11];
        out_p.surround_rgb[0]  = r[0x124 + 3]; out_p.surround_rgb[1]  = r[0x124 + 7]; out_p.surround_rgb[2]  = r[0x124 + 11];

        if (out_p.all_surround) {
            out_vis_rc = D3D11FlipRect{};
            out_csp_vis_clean = true;
        } else {
            out_vis_rc = compute_gpu_vp_canvas_aabb(out_p);
            CspOffscreenTileGrid grid{};
            out_csp_vis_clean = read_csp_offscreen_tile_grid(sp_mip.ptr, grid) &&
                                grid.rect_all_clean(out_vis_rc);
        }
        out_p.active = true;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_gpu_vp_rej_mask.fetch_or(1u << 14, std::memory_order_relaxed);
        return false;
    }
}

static void __fastcall detour_canvas_ruler_rebuild(void* self, const void* bg_color, const void* fg_color) {
    // Engine 72v2b (v3.7.53): During active 250Hz GPU Direct Viewport pan/zoom/rotate,
    // pace CanvasRulerView::RebuildCache (0x142FEF6C0) to 60Hz (every 16ms) whenever its
    // cached offscreen [self+0x240] already exists — eliminating 0.75ms/frame of 150x digit
    // CopyRectSimple + 800x tick DrawOverlayIntLine while keeping 60Hz smooth rulers & exact settle!
    // Note: CanvasRulerView paints BEFORE CanvasViewRenderer::Paint in the widget tree, so check
    // active pan/zoom/rotate + g_gpu_vp_last_bypass_ms instead of tl_gpu_vp.active!
    const bool is_ui = (GetCurrentThreadId() == g_canvas_blit_tid.load(std::memory_order_relaxed));
    const bool active_pan_zoom_rot = is_ui && !timeline_3d_state().is_brush_down_active() && (
        (tl_ui_space_dn && tl_ui_lmb_dn) || tl_ui_mmb_dn ||
        g_smooth_viewport.is_animating() ||
        (GetTickCount64() <= g_gpu_vp_xform_active_until_ms.load(std::memory_order_relaxed)));
    if (active_pan_zoom_rot && self &&
        (g_gpu_vp_last_bypass_ms.load(std::memory_order_relaxed) != 0ULL) &&
        !g_gpu_vp_need_cpu_settle.load(std::memory_order_relaxed) &&
        g_live_enabled.load(std::memory_order_relaxed) &&
        g_cfg_ext.exp_viewport_d3d11_flip && g_cfg_ext.exp_viewport_120fps_pacer) {
        void* cached_off = *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(self) + 0x240);
        if (cached_off != nullptr) {
            const uint64_t now_ms = GetTickCount64();
            GpuVpRulerSlot* slot = nullptr;
            for (auto& s : g_gpu_vp_ruler_slots) {
                if (s.self == self) { slot = &s; break; }
            }
            if (!slot) {
                for (auto& s : g_gpu_vp_ruler_slots) {
                    if (s.self == nullptr) { s.self = self; slot = &s; break; }
                }
            }
            // Stagger top & left rulers (never rebuild BOTH in the same frame!) + pace to 25Hz (40ms) during fast drag;
            // settles immediately to 100% pixel-exact rulers on release!
            if (slot && (tl_gpu_vp_ruler_rebuilt || (slot->last_rebuild_ms != 0ULL && now_ms < slot->last_rebuild_ms + 40ULL))) {
                slot->deferred = true;
                g_gpu_vp_ruler_skips.fetch_add(1, std::memory_order_relaxed);
                return;
            }
            if (slot) {
                slot->last_rebuild_ms = now_ms;
                slot->deferred = false;
            }
        }
    }
    if (is_ui) tl_gpu_vp_ruler_rebuilt = true;
    g_orig_canvas_ruler_rebuild(self, bg_color, fg_color);
}

static void mark_cpu_canvas_paint_coverage_seh(void* canvas_dc, const int32_t* dirty_cli_rect) noexcept {
    if (!canvas_dc || !dirty_cli_rect || !g_gpu_vp_window_off_stale.load(std::memory_order_acquire)) return;
    using GetDcOriginFn = void*(__fastcall*)(void* dst_dc, int32_t* out_pt2);
    using GetDcClipFn   = void*(__fastcall*)(void* dst_dc, int32_t* out_rc4);
    __try {
        const auto* dc = reinterpret_cast<const uint8_t*>(canvas_dc);
        void* dst_dc = *reinterpret_cast<void* const*>(dc);
        if (!dst_dc) return;
        void* dc_tgt_off = *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(dst_dc) + 0x128);
        if (!dc_tgt_off || dc_tgt_off != g_gpu_vp_stale_win_off) return;
        void** vtbl = *reinterpret_cast<void***>(dst_dc);
        int32_t dc_org[2]{ 0, 0 };
        int32_t dc_clip[4]{ 0, 0, 0, 0 };
        reinterpret_cast<GetDcOriginFn>(vtbl[0x10 / 8])(dst_dc, dc_org);
        reinterpret_cast<GetDcClipFn>(vtbl[0x20 / 8])(dst_dc, dc_clip);
        const int32_t* wrc = reinterpret_cast<const int32_t*>(dc + 8);
        int32_t cx0 = (dirty_cli_rect[0] > wrc[0]) ? dirty_cli_rect[0] : wrc[0];
        int32_t cy0 = (dirty_cli_rect[1] > wrc[1]) ? dirty_cli_rect[1] : wrc[1];
        int32_t cx1 = (dirty_cli_rect[2] < wrc[2]) ? dirty_cli_rect[2] : wrc[2];
        int32_t cy1 = (dirty_cli_rect[3] < wrc[3]) ? dirty_cli_rect[3] : wrc[3];
        if (dc_clip[2] > dc_clip[0] && dc_clip[3] > dc_clip[1]) {
            if (dc_clip[0] > cx0) cx0 = dc_clip[0];
            if (dc_clip[1] > cy0) cy0 = dc_clip[1];
            if (dc_clip[2] < cx1) cx1 = dc_clip[2];
            if (dc_clip[3] < cy1) cy1 = dc_clip[3];
        }
        if (cx1 <= cx0 || cy1 <= cy0) return;
        const int32_t wx0 = cx0 + dc_org[0];
        const int32_t wy0 = cy0 + dc_org[1];
        const int32_t wx1 = cx1 + dc_org[0];
        const int32_t wy1 = cy1 + dc_org[1];
        // Ignore tiny Navigator / sub-view widgets that don't intersect the main viewport
        if (wx1 <= g_gpu_vp_stale_clip_rc.left || wx0 >= g_gpu_vp_stale_clip_rc.right ||
            wy1 <= g_gpu_vp_stale_clip_rc.top  || wy0 >= g_gpu_vp_stale_clip_rc.bottom) {
            return;
        }
        tl_gpu_vp_cpu_painted_main = true;
        if (wx0 <= g_gpu_vp_stale_clip_rc.left + 2 && wy0 <= g_gpu_vp_stale_clip_rc.top + 2 &&
            wx1 >= g_gpu_vp_stale_clip_rc.right - 2 && wy1 >= g_gpu_vp_stale_clip_rc.bottom - 2) {
            g_gpu_vp_window_off_stale.store(false, std::memory_order_release);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

static void capture_smart_fill_viewport_transform_seh(void* self, void* canvas_dc) noexcept {
    if (!self || !canvas_dc) return;
    using ComputeViewRectFn  = int32_t*(__fastcall*)(void* self, int32_t* out_rc4, void* canvas_dc, const int32_t* cli_rc4);
    using ViewToClientRectFn = int32_t*(__fastcall*)(void* self, int32_t* out_rc4, void* canvas_dc, const int32_t* view_rc4);
    using GetDcOriginFn      = void*(__fastcall*)(void* dst_dc, int32_t* out_pt2);
    using GetDpiScaleFn      = double(__fastcall*)(void* dst_dc);
    static ComputeViewRectFn  fn_comp_vr = nullptr;
    static ViewToClientRectFn fn_v2c_rc  = nullptr;
    if (!fn_comp_vr) {
        fn_comp_vr = g_sym_table.helper_fn<ComputeViewRectFn>("CanvasViewRenderer::ComputeViewRect");
        fn_v2c_rc  = g_sym_table.helper_fn<ViewToClientRectFn>("CanvasViewRenderer::ViewToClientRect");
    }
    if (!fn_comp_vr || !fn_v2c_rc) return;
    __try {
        const auto* r  = reinterpret_cast<const uint8_t*>(self);
        const auto* dc = reinterpret_cast<const uint8_t*>(canvas_dc);
        void* dst_dc   = *reinterpret_cast<void* const*>(dc);
        if (!dst_dc) return;
        // Require main window backing offscreen so floating Sub Views / secondary views never hijack viewport_xf_!
        void* const win_off    = g_last_window_backing_off.load(std::memory_order_acquire);
        void* const dc_tgt_off = *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(dst_dc) + 0x128);
        if (win_off && dc_tgt_off && dc_tgt_off != win_off) return;
        const int32_t* wrc = reinterpret_cast<const int32_t*>(dc + 8);
        if ((wrc[2] - wrc[0]) < 400 || (wrc[3] - wrc[1]) < 300) return; // Main canvas only (skip Navigator)
        const int32_t mip_lvl = *reinterpret_cast<const int32_t*>(r + 0x90);
        if (mip_lvl < 0 || mip_lvl > 8) return;
        void** vtbl = *reinterpret_cast<void***>(dst_dc);
        int32_t dc_org[2]{ 0, 0 };
        reinterpret_cast<GetDcOriginFn>(vtbl[0x10 / 8])(dst_dc, dc_org);
        const double dpi = reinterpret_cast<GetDpiScaleFn>(vtbl[0x28 / 8])(dst_dc);
        if (!std::isfinite(dpi) || dpi < 0.5 || dpi > 4.5) return;

        int32_t view_rc[4]{};
        fn_comp_vr(self, view_rc, canvas_dc, wrc);
        if (view_rc[2] <= view_rc[0] || view_rc[3] <= view_rc[1]) return;
        int32_t dst_cli_rc[4]{};
        fn_v2c_rc(self, dst_cli_rc, canvas_dc, view_rc);
        const double cli_w = static_cast<double>(dst_cli_rc[2] - dst_cli_rc[0]);
        const double cli_h = static_cast<double>(dst_cli_rc[3] - dst_cli_rc[1]);
        const double vw    = static_cast<double>(view_rc[2] - view_rc[0]);
        const double vh    = static_cast<double>(view_rc[3] - view_rc[1]);
        if (cli_w <= 0.0 || cli_h <= 0.0 ||
            std::fabs(cli_w * dpi - vw) > 4.0 || std::fabs(cli_h * dpi - vh) > 4.0) {
            return;
        }

        CanvasViewportTransform xf{};
        xf.valid          = true;
        xf.dpi_scale      = dpi;
        if (std::fabs(dpi - 1.0) <= 1e-4) {
            xf.origin_x    = (dst_cli_rc[0] - view_rc[0]) + dc_org[0];
            xf.origin_y    = (dst_cli_rc[1] - view_rc[1]) + dc_org[1];
            xf.view_bias_x = 0.0;
            xf.view_bias_y = 0.0;
        } else {
            xf.origin_x    = dst_cli_rc[0] + dc_org[0];
            xf.origin_y    = dst_cli_rc[1] + dc_org[1];
            xf.view_bias_x = static_cast<double>(view_rc[0]);
            xf.view_bias_y = static_cast<double>(view_rc[1]);
        }
        xf.clip_x0        = wrc[0] + dc_org[0];
        xf.clip_y0        = wrc[1] + dc_org[1];
        xf.clip_x1        = wrc[2] + dc_org[0];
        xf.clip_y1        = wrc[3] + dc_org[1];
        std::memcpy(xf.matrix6, r + 0xC8, sizeof(xf.matrix6));
        xf.mip_scale      = static_cast<double>(1 << mip_lvl);
        xf.zoom_scale     = *reinterpret_cast<const double*>(r + 0x100);
        xf.half_px_center = *reinterpret_cast<const int32_t*>(r + 0x1374);
        xf.stamp_ms       = GetTickCount64();
        g_smart_fill.update_viewport_transform(xf);
        g_playback_scrub.note_canvas_viewport_rect(
            reinterpret_cast<HWND>(g_canvas_last_blit_hwnd.load(std::memory_order_relaxed)),
            xf.clip_x0, xf.clip_y0, xf.clip_x1, xf.clip_y1);
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

static bool read_canvas_view_matrix6_seh(const void* self, double out_m[6]) noexcept {
    if (!self || !out_m) return false;
    __try {
        std::memcpy(out_m, reinterpret_cast<const uint8_t*>(self) + 0xC8, sizeof(double) * 6u);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static void __fastcall detour_canvas_view_paint(void* self, void* canvas_dc, const int32_t* dirty_cli_rect) {
    g_gpu_vp_calls.fetch_add(1, std::memory_order_relaxed);
    const bool live_on = g_live_enabled.load(std::memory_order_relaxed);
    const bool is_ui = (GetCurrentThreadId() == g_canvas_blit_tid.load(std::memory_order_relaxed));

    // Engine 82 (Experimental): Full GPU Playback & Interactive Compositor (Playback, Scrub, Pan/Zoom/Rotate, Live Brush)
    // Tracks the active main CanvasViewRenderer on idle paints, renders eligible frames directly on the GPU
    // (zero CPU compositing), and skips Navigator sub-view paints while active.
    const uint64_t now_gp_ms_pre = GetTickCount64();
    bool vp_matrix_moved = false;
    if (is_ui && self && dirty_cli_rect && !timeline_3d_state().is_brush_down_active()) {
        const int64_t dw = static_cast<int64_t>(dirty_cli_rect[2]) - static_cast<int64_t>(dirty_cli_rect[0]);
        const int64_t dh = static_cast<int64_t>(dirty_cli_rect[3]) - static_cast<int64_t>(dirty_cli_rect[1]);
        if (dw > 0 && dh > 0 && dw * dh >= 262144LL) {
            double cur_m6[6]{};
            if (read_canvas_view_matrix6_seh(self, cur_m6)) {
                static thread_local const void* tl_prev_vp_self = nullptr;
                static thread_local double      tl_prev_vp_m6[6]{};
                if (tl_prev_vp_self == self && std::memcmp(cur_m6, tl_prev_vp_m6, sizeof(cur_m6)) != 0) {
                    vp_matrix_moved = true;
                }
                tl_prev_vp_self = self;
                std::memcpy(tl_prev_vp_m6, cur_m6, sizeof(cur_m6));
            }
        }
    }
    const bool held_pan_zoom_rot = is_ui && !timeline_3d_state().is_brush_down_active() && (
        (tl_ui_space_dn && tl_ui_lmb_dn) || tl_ui_mmb_dn || vp_matrix_moved);
    const bool active_pan_zoom_rot = held_pan_zoom_rot || (is_ui && !timeline_3d_state().is_brush_down_active() &&
        (now_gp_ms_pre <= g_gpu_vp_xform_active_until_ms.load(std::memory_order_relaxed)));
    if (is_ui && self && canvas_dc && dirty_cli_rect && !tl_gpu_vp.active) {
        // Keep g_canvas_content_gen advancing across edits even when full-window Engine 72 is OFF.
        g_gpu_canvas_write_dirty.store(false, std::memory_order_release);
        const uint64_t now_gp_ms = now_gp_ms_pre;
        const bool pb_active =
            (g_stats.playback_active_timers.load(std::memory_order_relaxed) > 0 || tl_play_start.active) &&
            !g_playback_scrub.is_dragging() &&
            !timeline_3d_state().lmb_scrub_hold.load(std::memory_order_relaxed) &&
            !timeline_3d_state().is_brush_down_active();
        const bool sf_active = g_smart_fill.has_active_session();
        const bool scrub_active = !sf_active && (
            g_playback_scrub.is_dragging() ||
            timeline_3d_state().lmb_scrub_hold.load(std::memory_order_relaxed) ||
            g_gpu_scrub_burst.is_burst_active(now_gp_ms)
        );
        // Only refresh g_gpu_last_pan_zoom_ms on actual held pan/zoom/rotate input or matrix movement
        // (never chain the xform grace timer back into last_pan_zoom_ms!).
        if (held_pan_zoom_rot && !sf_active && !scrub_active) {
            g_gpu_last_pan_zoom_ms.store(now_gp_ms, std::memory_order_relaxed);
            if (vp_matrix_moved) {
                g_gpu_vp_xform_active_until_ms.store(now_gp_ms + 70ULL, std::memory_order_relaxed);
            }
        }
        const uint64_t last_wheel_ms = g_gpu_last_wheel_zoom_ms.load(std::memory_order_relaxed);
        const uint64_t last_pz_ms    = g_gpu_last_pan_zoom_ms.load(std::memory_order_relaxed);
        const uint64_t last_brush_w_ms = g_gpu_last_brush_write_ms.load(std::memory_order_relaxed);
        const bool brush_active = !sf_active && !held_pan_zoom_rot && (
            timeline_3d_state().is_brush_down_active() ||
            (last_brush_w_ms != 0ULL && now_gp_ms >= last_brush_w_ms && (now_gp_ms - last_brush_w_ms) <= 150ULL)
        );
        // Tight <=100ms tail after pan/zoom/rotate release so native brush cursor & perspective rulers
        // return immediately without multi-second overlay blackout; yields immediately on brush stroke!
        const bool pan_zoom_active = !sf_active && !brush_active && (
            active_pan_zoom_rot ||
            g_smooth_viewport.is_animating() ||
            (last_wheel_ms != 0ULL && now_gp_ms >= last_wheel_ms && (now_gp_ms - last_wheel_ms) <= 100ULL) ||
            (last_pz_ms    != 0ULL && now_gp_ms >= last_pz_ms    && (now_gp_ms - last_pz_ms)    <= 100ULL)
        );
        const bool full_flip = live_on && g_cfg_ext.exp_viewport_d3d11_flip && g_cfg.accel_screen_blit_mt;
        const bool e72_handles_pan = full_flip && g_cfg_ext.exp_viewport_120fps_pacer &&
                                     g_d3d11_presenter.has_gpu_vp_ready() && !g_gpu_playback.is_playing_or_armed();
        GpuPlaybackController::InteractiveMode req_mode = GpuPlaybackController::InteractiveMode::None;
        if (live_on) {
            if (pb_active)                                req_mode = GpuPlaybackController::InteractiveMode::Playback;
            else if (scrub_active)                        req_mode = GpuPlaybackController::InteractiveMode::Scrub;
            else if (pan_zoom_active && !e72_handles_pan) req_mode = GpuPlaybackController::InteractiveMode::PanZoom;
            else if (brush_active && full_flip)           req_mode = GpuPlaybackController::InteractiveMode::LiveBrush;
        }
        void* const win_off = g_last_window_backing_off.load(std::memory_order_acquire);
        GpuViewportFrameParams gp_vp{};
        bool expect_settle = false;
        const auto verdict = g_gpu_playback.on_canvas_paint(
            self, canvas_dc, dirty_cli_rect, win_off,
            req_mode, full_flip,
            g_d3d11_presenter, g_fast_canvas_pool,
            g_cfg.parallel_for_threads >= 2 ? g_cfg.parallel_for_threads : 8u,
            gp_vp, expect_settle,
            g_gpu_scene_gen.load(std::memory_order_acquire),
            g_gpu_tile_write_seq.load(std::memory_order_acquire)
        );
        if (expect_settle) {
            tl_gp_expect_settle_blit = true;
        }
        if (verdict == GpuPlaybackController::PaintVerdict::BypassCpuPaint) {
            capture_smart_fill_viewport_transform_seh(self, canvas_dc);
            tl_gpu_vp = gp_vp;
            tl_gpu_vp_stamp_ms = GetTickCount64();
            g_d3d11_presenter.begin_gpu_vp_overlay_capture();
            return;
        }
        if (verdict == GpuPlaybackController::PaintVerdict::SkipSecondary) {
            return;
        }
    }
    const bool gpu_ready = g_d3d11_presenter.has_gpu_vp_ready();
    const bool no_pb_or_brush =
        (g_stats.playback_active_timers.load(std::memory_order_relaxed) == 0) &&
        !g_playback_scrub.is_dragging() &&
        !timeline_3d_state().lmb_scrub_hold.load(std::memory_order_relaxed) &&
        !timeline_3d_state().is_brush_down_active();
    if (is_ui && live_on) {
        if (!active_pan_zoom_rot) g_gpu_vp_rej_mask.fetch_or(1u << 0, std::memory_order_relaxed);
        else if (!gpu_ready)      g_gpu_vp_rej_mask.fetch_or(1u << 1, std::memory_order_relaxed);
        else if (!no_pb_or_brush) g_gpu_vp_rej_mask.fetch_or(1u << 2, std::memory_order_relaxed);
    }
    const bool eligible =
        live_on && is_ui && self && canvas_dc && dirty_cli_rect &&
        g_cfg_ext.exp_viewport_d3d11_flip && g_cfg_ext.exp_viewport_120fps_pacer &&
        active_pan_zoom_rot &&
        !tl_gpu_vp.active &&
        gpu_ready &&
        no_pb_or_brush;

    if (eligible) {
        g_gpu_vp_elig.fetch_add(1, std::memory_order_relaxed);
        void* const win_off = g_last_window_backing_off.load(std::memory_order_acquire);
        const uint64_t cur_gen = g_canvas_content_gen.load(std::memory_order_acquire);
        const bool settle_now = g_gpu_vp_need_cpu_settle.exchange(false, std::memory_order_acq_rel);
        const bool prev_unsup = g_gpu_vp_prev_unsupported.load(std::memory_order_acquire);
        if (!win_off)   g_gpu_vp_rej_mask.fetch_or(1u << 15, std::memory_order_relaxed);
        if (prev_unsup) g_gpu_vp_rej_mask.fetch_or(1u << 16, std::memory_order_relaxed);

        GpuViewportFrameParams p{};
        void* lvl_off = nullptr;
        void* lvl_ctrl = nullptr;
        D3D11FlipRect vis_rc{};
        bool csp_vis_clean = false;
        const bool want_bypass = (win_off != nullptr) && !settle_now && !prev_unsup;
        if (try_prepare_gpu_vp_frame_seh(self, canvas_dc, dirty_cli_rect, cur_gen, win_off, p, lvl_off, lvl_ctrl, vis_rc, csp_vis_clean)) {
            const bool tex_cached = p.all_surround ||
                g_d3d11_presenter.has_cached_canvas_tex(p.src_lvl0_off, p.lvl0_w, p.lvl0_h, cur_gen, vis_rc);
            if (want_bypass && p.active && (p.all_surround || (csp_vis_clean && tex_cached))) {
                if (g_p_file_history) g_p_file_history->on_canvas_view_painted(self, canvas_dc, cur_gen);
                capture_smart_fill_viewport_transform_seh(self, canvas_dc);
                release_boost_sp_ctrl_exact(lvl_ctrl);
                tl_gpu_vp = p;
                g_d3d11_presenter.begin_gpu_vp_overlay_capture();
                g_gpu_vp_last_bypass_ms.store(GetTickCount64(), std::memory_order_release);
                g_gpu_vp_last_clip_rc = RECT{ p.clip_x0, p.clip_y0, p.clip_x1, p.clip_y1 };
                g_gpu_vp_stale_win_off = p.window_off;
                g_gpu_vp_stale_clip_rc = g_gpu_vp_last_clip_rc;
                g_gpu_vp_window_off_stale.store(true, std::memory_order_release);
                return; // Engine 72v2: Bypass CPU CanvasViewRenderer::Paint -> RTX 5070 renders directly in <0.15ms!
            }
            // Frame 0, newly-exposed off-screen tile, mip boundary, or settle:
            // Run stock CPU paint ONCE so CSP composites any dirty visible tiles into GetLevel(mip_lvl),
            // then upload ONLY clean/newly-composited tiles to GPU VRAM stamped with post-paint gen!
            tl_in_gpu_vp_cpu_frame = true;
            tl_gpu_vp_unsupported_seen = false;
            tl_gpu_vp_cpu_clip[0] = p.clip_x0; tl_gpu_vp_cpu_clip[1] = p.clip_y0;
            tl_gpu_vp_cpu_clip[2] = p.clip_x1; tl_gpu_vp_cpu_clip[3] = p.clip_y1;
            g_gpu_canvas_write_dirty.store(false, std::memory_order_release);
            g_gpu_vp_cpu_paint_composited.store(false, std::memory_order_release);
            g_in_gpu_vp_cpu_paint_depth.fetch_add(1, std::memory_order_acq_rel);
            g_orig_canvas_view_paint(self, canvas_dc, dirty_cli_rect);
            g_in_gpu_vp_cpu_paint_depth.fetch_sub(1, std::memory_order_acq_rel);
            mark_cpu_canvas_paint_coverage_seh(canvas_dc, dirty_cli_rect);

            const uint64_t post_gen = g_canvas_content_gen.load(std::memory_order_acquire);
            if (g_p_file_history) g_p_file_history->on_canvas_view_painted(self, canvas_dc, post_gen);
            if (live_on && g_cfg.feature_smart_fill && g_cfg_ext.exp_smart_fill_retro_unfill) {
                capture_smart_fill_viewport_transform_seh(self, canvas_dc);
            }
            const bool did_comp = g_gpu_vp_cpu_paint_composited.load(std::memory_order_acquire);
            if (lvl_off && !p.all_surround && !g_gpu_canvas_write_dirty.load(std::memory_order_acquire)) {
                if (!g_d3d11_presenter.ensure_canvas_tex_uploaded(
                        lvl_off, post_gen, vis_rc, did_comp, g_fast_canvas_pool, interactive_canvas_threads())) {
                    g_gpu_vp_rej_mask.fetch_or(1u << 17, std::memory_order_relaxed);
                } else if (g_canvas_content_gen.load(std::memory_order_acquire) != post_gen ||
                           g_gpu_canvas_write_dirty.load(std::memory_order_acquire)) {
                    g_d3d11_presenter.invalidate_canvas_cache();
                }
            }
            release_boost_sp_ctrl_exact(lvl_ctrl);
            return;
        }
        if (lvl_ctrl) release_boost_sp_ctrl_exact(lvl_ctrl);
    } else if (is_ui && g_gpu_vp_need_cpu_settle.load(std::memory_order_relaxed)) {
        g_gpu_vp_need_cpu_settle.store(false, std::memory_order_release);
    }
    g_orig_canvas_view_paint(self, canvas_dc, dirty_cli_rect);
    if (is_ui) {
        if (g_p_file_history) {
            g_p_file_history->on_canvas_view_painted(self, canvas_dc, g_canvas_content_gen.load(std::memory_order_acquire));
        }
        if (live_on && g_cfg.feature_smart_fill && g_cfg_ext.exp_smart_fill_retro_unfill &&
            (g_smart_fill.has_active_session() || !timeline_3d_state().is_active_brush_stroke(400ULL))) {
            capture_smart_fill_viewport_transform_seh(self, canvas_dc);
        }
        mark_cpu_canvas_paint_coverage_seh(canvas_dc, dirty_cli_rect);
    }
}

// ============================================================================
// ENGINE 48 DETOURS (v3.5.8 / v3.7.1): AVX2 FillTileSubRect & FillTileFull
// ============================================================================
static void __fastcall detour_fill_tile_subrect(
    uint8_t*        tile,
    const int32_t*  rect,
    const uint32_t* color,
    const uint32_t* alpha
) {
    if (g_live_enabled.load(std::memory_order_relaxed) && g_cfg.accel_fill_rect_mt) {
        if (tile_fill_avx2::try_fill_tile_subrect_avx2(
                tile, rect, color, alpha, &g_stats, g_cfg.enable_stats)) {
            return;
        }
    }
    g_orig_fill_tile_subrect(tile, rect, color, alpha);
}

static void __fastcall detour_fill_tile_full(
    uint8_t*        tile,
    const uint32_t* color,
    const uint32_t* alpha
) {
    if (g_live_enabled.load(std::memory_order_relaxed) && g_cfg.accel_fill_rect_mt) {
        if (tile_fill_avx2::try_fill_tile_full_avx2(
                tile, color, alpha, &g_stats, g_cfg.enable_stats)) {
            return;
        }
    }
    g_orig_fill_tile_full(tile, color, alpha);
}

// ============================================================================
// ENGINE 49 & 50 DETOURS (v3.5.9): TileSlabBlock::LockSlot NT-Zero (0x143458940)
// & Zero-Div ViewportBilinear1Px (0x143423AA0)
// ============================================================================
static void* __fastcall detour_tile_slab_lock_slot(
    uint8_t*  slab,
    uint8_t** slot_ref,
    int32_t   read_only
) {
    ScopedRbSubTimer rb_sub(&tl_rf.slab_lk_ticks, &tl_rf.slab_lk_calls);
    if (g_live_enabled.load(std::memory_order_relaxed) && g_cfg.accel_tile_slab_pool &&
        slab && slot_ref && *slot_ref) {
        return tile_slab_lock_slot_nt_zero(slab, slot_ref, read_only, &g_stats, g_cfg.enable_stats);
    }
    return g_orig_tile_slab_lock_slot(slab, slot_ref, read_only);
}

static int32_t __fastcall detour_tile_slab_swap_in(void* slab, void* pwfile) {
    const bool en = g_live_enabled.load(std::memory_order_relaxed) && g_cfg_ext.exp_swap_fast_zlib;
    return g_swap_io_coalesce.swap_in(g_orig_tile_slab_swap_in, slab, pwfile, en);
}

static int32_t __fastcall detour_tile_slab_swap_out(void* slab, void* pwfile) {
    const bool en = g_live_enabled.load(std::memory_order_relaxed) && g_cfg_ext.exp_swap_fast_zlib;
    return g_swap_io_coalesce.swap_out(g_orig_tile_slab_swap_out, slab, pwfile, en);
}

static void* __fastcall detour_pwoff_lock_tile(
    void*   off,
    int32_t tile_idx,
    int32_t write_mode,
    void*   fallback_tile
) {
    if (write_mode != 0 && tl_slab_zero_mode == 0 && (tl_rf.active || g_in_parallel_for) && off && tile_idx >= 0 &&
        g_live_enabled.load(std::memory_order_relaxed) && g_cfg.accel_tile_slab_pool) {
        const auto* p = reinterpret_cast<const uint8_t*>(off);
        const uint8_t* te_beg = *reinterpret_cast<const uint8_t* const*>(p + 0x100);
        const uint8_t* te_end = *reinterpret_cast<const uint8_t* const*>(p + 0x108);
        if (te_beg && te_end > te_beg) {
            const ptrdiff_t n_tiles = (te_end - te_beg) / 0x48;
            if (tile_idx < n_tiles &&
                *reinterpret_cast<const uint64_t*>(te_beg + static_cast<size_t>(tile_idx) * 0x48u + 0x38u) == 0ULL) {
                const int32_t tw = *reinterpret_cast<const int32_t*>(p + 0xC0);
                const int32_t th = *reinterpret_cast<const int32_t*>(p + 0xC4);
                const int32_t tx = *reinterpret_cast<const int32_t*>(p + 0x90);
                const int32_t oh = *reinterpret_cast<const int32_t*>(p + 0x64);
                if (tw == 256 && th == 256 && tx > 0 && oh > 0) {
                    if (*reinterpret_cast<const int32_t*>(p + 0xD8) != 0) {
                        g_diag_lt_def_fill.fetch_add(1, std::memory_order_relaxed);
                    }
                    const int32_t tile_row = tile_idx / tx;
                    const int32_t valid_h  = oh - tile_row * 256;
                    if (valid_h > 0 && valid_h < 256) {
                        g_diag_lt_lt256.fetch_add(1, std::memory_order_relaxed);
                        ScopedPartialRowSlabZero partial_zero(0u, static_cast<uint32_t>(valid_h), true);
                        return g_orig_pwoff_lock_tile(off, tile_idx, write_mode, fallback_tile);
                    }
                    g_diag_lt_ge256.fetch_add(1, std::memory_order_relaxed);
                }
            }
        }
    }
    return g_orig_pwoff_lock_tile(off, tile_idx, write_mode, fallback_tile);
}

static void __fastcall detour_tl_track_eff_color(void* track, uint8_t* out_opt_color) {
    if (g_live_enabled.load(std::memory_order_relaxed) &&
        g_cfg_ext.exp_timeline_ui_turbo &&
        GetCurrentThreadId() == g_canvas_blit_tid.load(std::memory_order_relaxed)) {
        g_tl_track_color_cache.lookup_or_call(g_orig_tl_track_eff_color, track, out_opt_color);
        return;
    }
    g_orig_tl_track_eff_color(track, out_opt_color);
}

static BoostSharedPtr* __fastcall detour_tl_find_track_by_layer(
    void*           tl_mgr,
    BoostSharedPtr* out_track,
    BoostSharedPtr* layer_sp
) {
    if (g_live_enabled.load(std::memory_order_relaxed) &&
        g_cfg_ext.exp_timeline_ui_turbo &&
        GetCurrentThreadId() == g_canvas_blit_tid.load(std::memory_order_relaxed)) {
        static auto s_fn_has_prop = g_sym_table.helper_fn<TlFindTrackByLayerCache::HasPropTypeFn>("Layer::HasPropType");
        static auto s_fn_sp_dtor  = g_sym_table.helper_fn<TlFindTrackByLayerCache::SpDtorFn>("SharedPtr::Dtor");
        if (!s_fn_has_prop) s_fn_has_prop = g_sym_table.helper_fn<TlFindTrackByLayerCache::HasPropTypeFn>("Layer::HasPropType");
        if (!s_fn_sp_dtor)  s_fn_sp_dtor  = g_sym_table.helper_fn<TlFindTrackByLayerCache::SpDtorFn>("SharedPtr::Dtor");
        return g_tl_find_track_cache.find_or_call(
            g_orig_tl_find_track, s_fn_has_prop, s_fn_sp_dtor, tl_mgr, out_track, layer_sp);
    }
    return g_orig_tl_find_track(tl_mgr, out_track, layer_sp);
}

static uint8_t* __fastcall detour_tl_layer_eff_color(uint8_t* out_opt_color, BoostSharedPtr* layer_sp) {
    if (g_live_enabled.load(std::memory_order_relaxed) &&
        g_cfg_ext.exp_timeline_ui_turbo &&
        GetCurrentThreadId() == g_canvas_blit_tid.load(std::memory_order_relaxed)) {
        static auto s_fn_sp_dtor = g_sym_table.helper_fn<TlLayerEffectiveColorCache::SpDtorFn>("SharedPtr::Dtor");
        if (!s_fn_sp_dtor) s_fn_sp_dtor = g_sym_table.helper_fn<TlLayerEffectiveColorCache::SpDtorFn>("SharedPtr::Dtor");
        return g_tl_layer_color_cache.lookup_or_call(
            g_orig_tl_layer_eff_color, s_fn_sp_dtor, out_opt_color, layer_sp);
    }
    return g_orig_tl_layer_eff_color(out_opt_color, layer_sp);
}

static void __fastcall detour_viewport_bilinear_1px(
    uint8_t*        dst_rgb,
    uint8_t*        dst_alpha,
    const uint32_t* src_rgb,
    const uint8_t*  src_alpha,
    const int32_t*  pos_fp8
) {
    if (g_live_enabled.load(std::memory_order_relaxed) && g_cfg.accel_viewport_bilinear &&
        dst_rgb && dst_alpha && src_rgb && src_alpha && pos_fp8) {
        fast_viewport_bilinear_1px(dst_rgb, dst_alpha, src_rgb, src_alpha, pos_fp8);
        if (g_cfg.enable_stats) {
            thread_local uint32_t tl_vb1_calls = 0;
            if (++tl_vb1_calls >= 256u) {
                g_stats.viewport_bilinear_1px_calls.fetch_add(tl_vb1_calls, std::memory_order_relaxed);
                tl_vb1_calls = 0;
            }
        }
        return;
    }
    g_orig_viewport_bilinear_1px(dst_rgb, dst_alpha, src_rgb, src_alpha, pos_fp8);
}

// ============================================================================
// ENGINES 52-54 DETOURS (v3.5.12): Window/Palette Drag Lag Elimination
//   E52: MonitorInfo + DPI 500ms Cache (0x141B61450)
//   E53: High-Polling-Rate Drag Coalescer (0x141E71DE0)
//   E54: Fast Pure-Translation MoveWindow IAT (USER32!MoveWindow)
// ============================================================================
static void __fastcall detour_get_mon_info_dpi(
    void*    out_info_58h,
    int32_t* out_is_primary,
    HMONITOR hmon
) {
    if (g_live_enabled.load(std::memory_order_relaxed) && g_cfg.accel_win32_ui_guards) {
        MonitorInfoDpiCache::lookup_or_call(
            g_orig_mon_dpi, out_info_58h, out_is_primary, hmon, g_stats, g_cfg.enable_stats
        );
        return;
    }
    g_orig_mon_dpi(out_info_58h, out_is_primary, hmon);
}

static void __fastcall detour_drag_handler(
    void*          drag_mgr,
    const int32_t* pt_xy,
    uint32_t       mod_flags,
    int32_t        flag
) {
    if (g_live_enabled.load(std::memory_order_relaxed) && g_cfg.accel_win32_ui_guards) {
        g_drag_coalescer.on_drag_move(
            g_orig_drag_handler, drag_mgr, pt_xy, mod_flags, flag, g_stats, g_cfg.enable_stats
        );
        return;
    }
    g_orig_drag_handler(drag_mgr, pt_xy, mod_flags, flag);
}

static void __fastcall detour_tl_set_track_open_impl(
    void*           ctrl,
    BoostSharedPtr* sp_layer,
    BoostSharedPtr* sp_sub,
    int32_t         new_open
) {
    g_tl_scroll_cache.bump_epoch();
    if (g_live_enabled.load(std::memory_order_relaxed) && g_cfg_ext.feature_timeline_folder_click) {
        g_tl_folder_click.on_before_set_track_open(ctrl, sp_layer, sp_sub, new_open);
    }
    g_orig_tl_set_track_open(ctrl, sp_layer, sp_sub, new_open);
}

static thread_local bool tl_in_e69_flush = false;
static void e69_maybe_flush_after_dispatch(const MSG* msg, bool from_post_dispatch) noexcept;
static int32_t __fastcall detour_pretranslate_msg(const MSG* msg) {
    static thread_local uint32_t tl_prev_msg_id      = 0u;
    static thread_local WPARAM   tl_prev_msg_wp      = 0u;
    static thread_local HWND     tl_prev_msg_hwnd    = nullptr;
    static thread_local uint64_t tl_prev_msg_end_qpc = 0ULL;
    static thread_local ULONG64  tl_prev_msg_end_cyc = 0ULL;
    static thread_local bool     tl_pumping_wmtimer  = false;
    static thread_local bool     tl_pumping_key      = false;
    if (msg) {
        const UINT mm = msg->message;
        if (mm == WM_QUIT) {
            return g_orig_pretranslate_msg(msg);
        }
        {
            const DWORD cur_tid = GetCurrentThreadId();
            if (cur_tid == g_ui_tid.load(std::memory_order_relaxed) ||
                cur_tid == g_canvas_blit_tid.load(std::memory_order_relaxed)) {
                // Gen-1+ hot-reload compatibility: Gen-0 WndProc from older builds may not recognize the
                // reassigned kMsgFlushToolOptRebuild (WM_APP+0x58), so service it right here on the UI thread.
                if (mm == ToolPropertyRebuildCoalescer::kMsgFlushToolOptRebuild &&
                    g_toolopt_coalescer.has_pending()) {
                    gen_cb_on_flush_toolopt();
                    return 1;
                }
                const int cb_req = g_cold_bench_ui_req.exchange(0, std::memory_order_acq_rel);
                if (cb_req == 1) {
                    if (g_stats.playback_active_timers.load(std::memory_order_relaxed) > 0) {
                        g_expanded_actions.trigger_native_play_stop_command();
                    }
                    g_cold_bench_force_cold.store(true, std::memory_order_release);
                    g_expanded_actions.trigger_native_play_stop_command();
                } else if (cb_req == 2) {
                    if (g_stats.playback_active_timers.load(std::memory_order_relaxed) > 0 ||
                        !g_live_enabled.load(std::memory_order_relaxed)) {
                        g_expanded_actions.trigger_native_play_stop_command();
                    }
                }
                if (mm == 0x7FF0u /*WT_PACKET*/ || mm == 0x7FF5u /*WT_PROXIMITY*/) {
                    g_wt_prox_guard.note_wintab_msg(mm, msg->lParam, msg->pt, rb_now_us());
                } else if (mm == WM_LBUTTONDOWN || mm == WM_MOUSEMOVE) {
                    const bool wt_guard_on =
                        g_live_enabled.load(std::memory_order_relaxed) &&
                        g_cfg_ext.exp_brush_draw_turbo;
                    g_wt_prox_guard.maybe_recover_on_mouse_msg(
                        msg, rb_now_us(), g_cfg_ext.exp_wt_prox_stale_ms, wt_guard_on);
                }
            }
        }
        // v3.7.40: Track ONLY true CPU-busy (>3ms wall AND >1.5ms thread CPU cycles via QueryThreadCycleTime!)
        // DispatchMessageW calls — 100% immune to GetTickCount()'s 15.6ms quantum AND GetMessageW idle sleep!
        // Also captures non-canvas WM_PAINT (Navigator/Timeline/Layer panels!) AND filters strictly to Turbo-ON!
        if (GetCurrentThreadId() == g_canvas_blit_tid.load(std::memory_order_relaxed)) {
            const HWND d3d_h = g_d3d11_presenter.active_hwnd();
            if (d3d_h) {
                const auto cur_owner = g_d3d11_presenter.attach_owner();
                const bool invalid_win = !IsWindow(d3d_h);
                const bool live_now = g_live_enabled.load(std::memory_order_relaxed);
                if (invalid_win || !live_now) {
                    g_d3d11_presenter.detach(D3D11FlipPresenter::AttachOwner::None, !invalid_win);
                } else if (cur_owner == D3D11FlipPresenter::AttachOwner::ViewportFlip &&
                           (!g_cfg_ext.exp_viewport_d3d11_flip || !g_cfg.accel_screen_blit_mt)) {
                    g_d3d11_presenter.detach(D3D11FlipPresenter::AttachOwner::ViewportFlip, true);
                } else if (cur_owner == D3D11FlipPresenter::AttachOwner::PlaybackLease &&
                           !g_cfg_ext.exp_gpu_playback) {
                    g_d3d11_presenter.detach(D3D11FlipPresenter::AttachOwner::PlaybackLease, true);
                }
            }
            const HWND canvas_h_cur = reinterpret_cast<HWND>(g_canvas_last_blit_hwnd.load(std::memory_order_relaxed));
            const bool canvas_h_valid = (canvas_h_cur != nullptr && IsWindow(canvas_h_cur) != FALSE);
            // v3.7.59 / v3.7.63: Promote queued hardware keyboard messages (WM_KEYFIRST..WM_KEYLAST, strict FIFO)
            // ahead of posted Wintab WT_PACKET / 0x8002 / WM_MOUSEMOVE / WM_TIMER so 250Hz stylus hover
            // can never starve WM_KEYUP past CSP's 200ms temporary-tool-switch hold threshold!
            // CRITICAL (v3.7.63): Use peek_msg_remove_preserve_quit() + IsWindow(canvas_h_cur) because
            // Win32 PeekMessageW(nullptr, WM_KEYFIRST, WM_KEYLAST, PM_REMOVE) NEVER filters out WM_QUIT!
            if (canvas_h_valid && !tl_pumping_key && !tl_pumping_wmtimer && !tl_in_e69_flush &&
                g_live_enabled.load(std::memory_order_relaxed) &&
                WmTimerStarvationGuard::should_pump_keyboard_before(mm) &&
                t_in_composite_or_3d == 0 && t_in_pure_ui_overlay_op == 0 && !tl_rf.active &&
                ((GetQueueStatus(QS_KEY) & (QS_KEY | (QS_KEY << 16))) != 0u) &&
                !is_csp_modal_dialog_blocking_shortcuts(0u)) {
                tl_pumping_key = true;
                MSG km{};
                for (int kp = 0; kp < 8; ++kp) {
                    if (!WmTimerStarvationGuard::peek_msg_remove_preserve_quit(&km, nullptr, WM_KEYFIRST, WM_KEYLAST)) break;
                    g_wm_timer_guard.note_key_promoted();
                    if (!detour_pretranslate_msg(&km)) {
                        TranslateMessage(&km);
                        DispatchMessageW(&km);
                    }
                }
                tl_pumping_key = false;
            }
            // v3.7.56: Prevent Win32 WM_TIMER starvation behind high-rate Wintab WT_PACKET / WM_MOUSEMOVE +
            // Engine 69v5 UpdateWindow(), ensuring PWUndoModel's UndoDelayInterval timer fires on time!
            if (canvas_h_valid) {
                const uint64_t tmr_now_us = rb_now_us();
                if (mm == WM_TIMER && msg->hwnd == canvas_h_cur) {
                    g_wm_timer_guard.note_timer_dispatched(tmr_now_us);
                } else if (!tl_pumping_wmtimer && !tl_pumping_key && !tl_in_e69_flush &&
                           g_live_enabled.load(std::memory_order_relaxed) &&
                           t_in_composite_or_3d == 0 && t_in_pure_ui_overlay_op == 0 && !tl_rf.active) {
                    const auto pump = g_wm_timer_guard.decide_pump(tmr_now_us, mm);
                    if (pump != WmTimerStarvationGuard::PumpAction::None &&
                        !(pump == WmTimerStarvationGuard::PumpAction::PeekOnly &&
                          timeline_3d_state().is_active_brush_stroke(150ULL)) &&
                        !is_csp_modal_dialog_blocking_shortcuts(0u)) {
                        tl_pumping_wmtimer = true;
                        MSG tm{};
                        if (WmTimerStarvationGuard::peek_msg_remove_preserve_quit(&tm, canvas_h_cur, WM_TIMER, WM_TIMER)) {
                            g_wm_timer_guard.note_timer_dispatched(tmr_now_us);
                            g_wm_timer_guard.note_peek_dispatched();
                            DispatchMessageW(&tm);
                        } else if (pump == WmTimerStarvationGuard::PumpAction::UrgentUndo &&
                                   g_wm_timer_guard.allow_urgent_fallback_send(tmr_now_us)) {
                            g_wm_timer_guard.note_timer_dispatched(tmr_now_us);
                            g_wm_timer_guard.note_urgent_send_dispatched();
                            SendMessageW(canvas_h_cur, WM_TIMER, 1, 0);
                        }
                        tl_pumping_wmtimer = false;
                    }
                }
            }
            // v3.7.54: Erase expired top HUD pill immediately on the UI thread (works with Turbo ON or OFF!).
            g_playback_scrub.poll_hud_expiry(canvas_h_cur, GetTickCount64(), false);
            const bool prev_is_canvas_paint = (tl_prev_msg_id == WM_PAINT && tl_prev_msg_hwnd == canvas_h_cur);
            static const uint64_t s_pt_qpc_freq = []() noexcept {
                LARGE_INTEGER f{};
                QueryPerformanceFrequency(&f);
                return (f.QuadPart > 0) ? static_cast<uint64_t>(f.QuadPart) : 10000000ULL;
            }();
            const uint64_t entry_now_q = rb_qpc_now();
            uint32_t prev_wall_us_rec = 0u;
            uint32_t prev_cpu_us_rec  = 0u;
            if (tl_prev_msg_end_qpc != 0ULL && entry_now_q > tl_prev_msg_end_qpc) {
                const uint64_t dt_us = rb_qpc_to_us(entry_now_q - tl_prev_msg_end_qpc);
                prev_wall_us_rec = static_cast<uint32_t>(std::min<uint64_t>(dt_us, 999999ULL));
                ULONG64 d_cyc = 0ULL;
                if (tl_prev_msg_end_cyc != 0ULL && dt_us >= 1500ULL && dt_us <= 150000ULL) {
                    ULONG64 now_cyc = 0ULL;
                    QueryThreadCycleTime(GetCurrentThread(), &now_cyc);
                    d_cyc = (now_cyc > tl_prev_msg_end_cyc) ? (now_cyc - tl_prev_msg_end_cyc) : 0ULL;
                    const uint64_t cpu_est_us = static_cast<uint64_t>(d_cyc / 4500ULL);
                    prev_cpu_us_rec = static_cast<uint32_t>(std::min<uint64_t>(cpu_est_us, dt_us));
                }
                if (tl_prev_msg_id == 0x7FF0u) {
                    g_last_wt_dispatch_cpu_us.store(prev_cpu_us_rec, std::memory_order_relaxed);
                }
                if (!prev_is_canvas_paint &&
                    g_live_enabled.load(std::memory_order_relaxed) &&
                    g_pacer_first_input_qpc.load(std::memory_order_relaxed) != 0ULL &&
                    dt_us >= 500ULL && dt_us <= 150000ULL &&
                    d_cyc >= 1575000ULL) {
                    const uint64_t rec_us = prev_cpu_us_rec;
                    if (tl_prev_msg_id == WM_PAINT) {
                        g_sdisp_ncpaint.note(rec_us);
                        g_sdisp_last_ncp_hwnd.store(reinterpret_cast<uintptr_t>(tl_prev_msg_hwnd), std::memory_order_relaxed);
                        g_sdisp_last_ncp_us.store(rec_us, std::memory_order_relaxed);
                    } else if (tl_prev_msg_id >= WM_MOUSEFIRST && tl_prev_msg_id <= WM_MOUSELAST) {
                        g_sdisp_mouse.note(rec_us);
                    } else if (tl_prev_msg_id >= 0x7FF0u && tl_prev_msg_id <= 0x7FFFu) {
                        g_sdisp_wt.note(rec_us);
                    } else if (tl_prev_msg_id == 0x8002u) {
                        g_sdisp_8002.note(rec_us);
                    } else if (tl_prev_msg_id == WM_TIMER) {
                        g_sdisp_tmr.note(rec_us);
                        g_sdisp_last_tmr_id.store(static_cast<uint64_t>(tl_prev_msg_wp), std::memory_order_relaxed);
                        g_sdisp_last_tmr_us.store(rec_us, std::memory_order_relaxed);
                    } else {
                        g_sdisp_oth.note(rec_us);
                        g_sdisp_last_oth_msg.store(tl_prev_msg_id, std::memory_order_relaxed);
                        g_sdisp_last_oth_us.store(rec_us, std::memory_order_relaxed);
                    }
                }
            }
            // v3.7.50: Fast cached UI-thread modifier/button state (0 syscalls on WM_MOUSEMOVE hot path!)
            const uint64_t cur_tick_ms = GetTickCount64();
            if (msg->pt.x != 0 || msg->pt.y != 0) {
                tl_ui_cursor_pt    = msg->pt;
                tl_ui_cursor_valid = true;
            }
            const bool need_full_key_sync =
                (mm == WM_KEYDOWN || mm == WM_SYSKEYDOWN || mm == WM_KEYUP || mm == WM_SYSKEYUP ||
                 mm == WM_LBUTTONDOWN || mm == WM_LBUTTONUP || mm == WM_NCLBUTTONUP ||
                 mm == WM_MBUTTONDOWN || mm == WM_MBUTTONUP ||
                 mm == WM_ACTIVATE || mm == WM_ACTIVATEAPP || mm == WM_SETFOCUS || mm == WM_KILLFOCUS ||
                 mm == WM_CAPTURECHANGED || mm == WM_CANCELMODE ||
                 (cur_tick_ms - tl_ui_keys_sync_ms >= 8ULL));
            if (need_full_key_sync) {
                tl_ui_space_dn     = (GetKeyState(VK_SPACE)   & 0x8000) != 0;
                tl_ui_lmb_dn       = (GetKeyState(VK_LBUTTON) & 0x8000) != 0;
                tl_ui_mmb_dn       = (GetKeyState(VK_MBUTTON) & 0x8000) != 0;
                tl_ui_ctrl_dn      = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
                tl_ui_shift_dn     = (GetKeyState(VK_SHIFT)   & 0x8000) != 0;
                tl_ui_keys_sync_ms = cur_tick_ms;
            }
            if (mm == WM_MOUSEMOVE) {
                tl_ui_lmb_dn   = (msg->wParam & MK_LBUTTON) != 0;
                tl_ui_mmb_dn   = (msg->wParam & MK_MBUTTON) != 0;
                tl_ui_ctrl_dn  = (msg->wParam & MK_CONTROL) != 0;
                tl_ui_shift_dn = (msg->wParam & MK_SHIFT)   != 0;
            } else if (mm == WM_LBUTTONDOWN) {
                tl_ui_lmb_dn = true;
            } else if (mm == WM_LBUTTONUP || mm == WM_NCLBUTTONUP) {
                tl_ui_lmb_dn = false;
            } else if (mm == WM_MBUTTONDOWN) {
                tl_ui_mmb_dn = true;
            } else if (mm == WM_MBUTTONUP) {
                tl_ui_mmb_dn = false;
            } else if (mm == WM_KEYDOWN && msg->wParam == VK_SPACE) {
                tl_ui_space_dn = true;
            } else if (mm == WM_KEYUP && msg->wParam == VK_SPACE) {
                tl_ui_space_dn = false;
                g_gpu_vp_xform_active_until_ms.store(0ULL, std::memory_order_relaxed);
            }
            if (mm == 0x8002u) {
                g_pacer_last_8002_qpc.store(entry_now_q, std::memory_order_relaxed);
            }
            const bool is_space_held_now = tl_ui_space_dn;
            const bool is_lmb_held_now   = tl_ui_lmb_dn;
            const bool is_mmb_held_now   = tl_ui_mmb_dn;

            // Engine 74v2 (WintabSmoothMotionBridge) DISABLED in v3.7.54:
            // Live telemetry proved multi-monitor Wintab calibration drifted to err=310.8px
            // (sx=0.0762, sy=0.1135) and double-dispatched synthetic WM_MOUSEMOVE right after
            // CSP's native WT_PACKET while dropping OS moves (and resetting at >14ms frames),
            // causing violent cursor ping-pong & canvas jumping during View Zoom & Rotate!
            // Engine 74 (StylusInputUncapper @ PWInputStabilizer::PushPoint) stays 100% active.
            if (mm == WM_DISPLAYCHANGE || mm == 0x02E0u || mm == WM_EXITSIZEMOVE ||
                (mm == WM_MOVE && cur_tick_ms >= g_pacer_mon_refresh_ms.load(std::memory_order_relaxed) + 250ULL)) {
                if (mm == WM_DISPLAYCHANGE || mm == 0x02E0u) {
                    g_wt_motion_bridge.reset_calibration();
                }
                g_pacer_mon_refresh_ms.store(cur_tick_ms, std::memory_order_relaxed);
                HWND hz_h = canvas_h_cur ? canvas_h_cur : msg->hwnd;
                if (hz_h && IsWindow(hz_h)) {
                    const uint32_t hz = g_smooth_viewport.refresh_monitor_hz(hz_h);
                    g_pacer_cached_mon_hz.store(clamp_monitor_refresh_hz(hz), std::memory_order_relaxed);
                }
            }

            // v3.7.45 / v3.7.50 Engine 69v3 & Engine 75v3: Flush deferred VBlank / ruler-tick / chrome rects cleanly.
            if (canvas_h_cur) {
                const bool is_release_or_state_msg =
                    (mm == WM_LBUTTONUP || mm == WM_NCLBUTTONUP || mm == 0x0247u /*WM_POINTERUP*/ ||
                     mm == WM_RBUTTONUP || mm == WM_MBUTTONUP || mm == WM_KEYUP || mm == WM_SYSKEYUP ||
                     mm == WM_CAPTURECHANGED || mm == WM_CANCELMODE || mm == WM_ACTIVATE ||
                     mm == WM_ACTIVATEAPP || mm == WM_KILLFOCUS || mm == WM_SIZE ||
                     mm == WM_COMMAND);
                const bool pacer_disabled =
                    !g_live_enabled.load(std::memory_order_relaxed) || !g_cfg_ext.exp_viewport_120fps_pacer;
                if (g_vblank_dirty_pacer.has_pending() &&
                    (pacer_disabled || (!is_mmb_held_now && !(is_lmb_held_now && is_space_held_now)) ||
                     is_release_or_state_msg || (mm == WM_PAINT && msg->hwnd == canvas_h_cur))) {
                    flush_vblank_deferred_to_hwnd(canvas_h_cur, false);
                }
                if (g_ruler_tick_guard.has_pending()) {
                    const bool in_stroke_or_drag =
                        (is_lmb_held_now && !is_space_held_now) ||
                        (!is_space_held_now && !is_mmb_held_now &&
                         timeline_3d_state().is_active_brush_stroke(250ULL));
                    const bool should_flush_ruler = in_stroke_or_drag
                        ? (pacer_disabled || is_release_or_state_msg)
                        : (pacer_disabled || is_space_held_now || is_mmb_held_now || is_release_or_state_msg ||
                           mm == WM_LBUTTONDOWN || mm == 0x0246u ||
                           g_ruler_tick_guard.needs_periodic_flush(cur_tick_ms, 45ULL) ||
                           (mm == WM_TIMER && g_ruler_tick_guard.needs_periodic_flush(cur_tick_ms, 30ULL)));
                    if (should_flush_ruler) {
                        const bool force_r = pacer_disabled || is_release_or_state_msg || is_space_held_now || is_mmb_held_now;
                        flush_ruler_ticks_to_hwnd(canvas_h_cur, force_r);
                    }
                }
                if (g_chrome_strip_guard.has_pending() &&
                    (pacer_disabled || (!is_mmb_held_now && !(is_lmb_held_now && is_space_held_now)) ||
                     is_release_or_state_msg || g_chrome_strip_guard.needs_periodic_flush(cur_tick_ms, 250ULL))) {
                    const bool force_c = pacer_disabled || is_release_or_state_msg || (!is_mmb_held_now && !(is_lmb_held_now && is_space_held_now));
                    flush_chrome_strip_to_hwnd(canvas_h_cur, force_c);
                }
                if (g_timeline_bbox_guard.has_pending()) {
                    RECT cur_tl{};
                    const bool tl_still_visible = g_temp_loop.get_layout_rect(cur_tl, canvas_h_cur);
                    const bool cursor_on_tl =
                        tl_ui_cursor_valid &&
                        g_temp_loop.has_screen_timeline_rect() &&
                        g_temp_loop.is_screen_pt_near_timeline(tl_ui_cursor_pt, 16);
                    const bool pan_drag_now = is_mmb_held_now || is_space_held_now;
                    bool force_tl_flush = false;
                    if (g_timeline_bbox_guard.should_flush_pending(
                            pacer_disabled,
                            tl_still_visible,
                            cursor_on_tl,
                            pan_drag_now,
                            timeline_3d_state().is_brush_down_active(),
                            g_pacer_dirty_pending.load(std::memory_order_relaxed),
                            cur_tick_ms,
                            mm,
                            force_tl_flush)) {
                        flush_timeline_bbox_to_hwnd(canvas_h_cur, force_tl_flush);
                    }
                }
                // Engine 72v2: Trigger ONE clean CPU settle paint after pan/zoom/rotate ends or pauses > 45ms
                // so CSP's CPU PWCanvasViewCache & window backing offscreen stay 100.000% synced at rest!
                if (mm == WM_LBUTTONDOWN || mm == WM_MBUTTONDOWN || (mm == WM_KEYDOWN && msg->wParam == VK_SPACE)) {
                    g_gpu_vp_prev_unsupported.store(false, std::memory_order_release);
                }
                const uint64_t last_bp_ms = g_gpu_vp_last_bypass_ms.load(std::memory_order_relaxed);
                if (last_bp_ms != 0ULL) {
                    const bool pan_zoom_still_held = (is_mmb_held_now || (is_lmb_held_now && is_space_held_now));
                    // v3.7.54 FIX: Never fire mid-drag 45ms settle while Space+LMB/MMB is still held!
                    // Only settle cleanly on actual gesture release/state change, with stale_vp_guard
                    // protecting tex_mirror_ until CSP runs a genuine CPU CanvasViewRenderer::Paint!
                    const bool need_settle = pacer_disabled || is_release_or_state_msg || !pan_zoom_still_held;
                    if (need_settle) {
                        g_gpu_vp_last_bypass_ms.store(0ULL, std::memory_order_release);
                        g_gpu_vp_need_cpu_settle.store(true, std::memory_order_release);
                        if (g_gpu_vp_last_clip_rc.right > g_gpu_vp_last_clip_rc.left &&
                            g_gpu_vp_last_clip_rc.bottom > g_gpu_vp_last_clip_rc.top) {
                            // Re-mark any deferred CanvasRulerView dirty and invalidate top+left rulers
                            // (stale_vp_guard guarantees zero stale window_off pixels ever flash in viewport!)
                            for (auto& rs : g_gpu_vp_ruler_slots) {
                                if (rs.self && rs.deferred) {
                                    __try {
                                        *reinterpret_cast<int32_t*>(reinterpret_cast<uint8_t*>(rs.self) + 0x260) = 1;
                                    } __except (EXCEPTION_EXECUTE_HANDLER) {}
                                    rs.deferred = false;
                                }
                                rs.last_rebuild_ms = 0ULL;
                            }
                            RECT settle_rc = g_gpu_vp_last_clip_rc;
                            settle_rc.left = (settle_rc.left > 32) ? (settle_rc.left - 32) : 0;
                            settle_rc.top  = (settle_rc.top  > 48) ? (settle_rc.top  - 48) : 0;
                            ::InvalidateRect(canvas_h_cur, &settle_rc, FALSE);
                            g_pacer_dirty_pending.store(true, std::memory_order_release);
                        }
                    }
                }
            }
            const uint16_t sp_flags =
                (is_space_held_now ? 1u : 0u) |
                (is_lmb_held_now ? 2u : 0u) |
                ((msg->hwnd == canvas_h_cur) ? 4u : 0u) |
                ((g_pacer_dirty_pending.load(std::memory_order_relaxed) || g_vblank_dirty_pacer.has_pending()) ? 8u : 0u);
            g_slow_pin_rec.note_msg(
                entry_now_q, s_pt_qpc_freq,
                mm, static_cast<uint32_t>(msg->wParam & 0xFFFFFFFFu),
                msg->pt.x, msg->pt.y,
                static_cast<uint32_t>(msg->time), GetTickCount(),
                sp_flags, prev_wall_us_rec, prev_cpu_us_rec);
            // Any window geometry / activation / popup / display event forces next E71 blit to full-sync!
            if (mm == WM_SIZE || mm == WM_MOVE || mm == WM_WINDOWPOSCHANGED || mm == WM_SHOWWINDOW ||
                mm == WM_ACTIVATE || mm == WM_ACTIVATEAPP || mm == WM_SETFOCUS || mm == WM_KILLFOCUS ||
                mm == WM_DISPLAYCHANGE || mm == 0x02E0u /*WM_DPICHANGED*/ ||
                mm == WM_ENTERSIZEMOVE || mm == WM_EXITSIZEMOVE || mm == WM_NCPAINT ||
                mm == WM_ERASEBKGND || mm == WM_SYSCOMMAND) {
                g_blit_screen_epoch.fetch_add(1, std::memory_order_release);
                if (mm == WM_SIZE || mm == WM_DISPLAYCHANGE || mm == 0x02E0u) {
                    g_gpu_vp_window_off_stale.store(false, std::memory_order_release);
                }
                if (mm == WM_DISPLAYCHANGE || mm == 0x02E0u) {
                    g_d3d11_presenter.request_full_sync();
                }
            }
            // v3.7.43 Engine 73: Invalidate guide-layer structural cache on any non-pan/zoom click,
            // non-modifier key press, menu/command, or activation event (Space+Drag pan/zoom stays cached!).
            const bool is_space_held = is_space_held_now;
            if (mm == WM_COMMAND || mm == WM_ACTIVATE || mm == WM_SETFOCUS ||
                mm == WM_RBUTTONDOWN || mm == WM_RBUTTONUP ||
                mm == WM_SIZE || mm == WM_DISPLAYCHANGE || mm == 0x02E0u) {
                if (mm == WM_COMMAND) { g_gpu_scene_gen.fetch_add(1, std::memory_order_release); g_gpu_tile_write_seq.fetch_add(1, std::memory_order_release); g_canvas_content_gen.fetch_add(1, std::memory_order_release); }
                g_guide_layer_cache.bump_epoch();
                g_tl_track_color_cache.bump_epoch();
                g_tl_find_track_cache.bump_epoch();
                g_tl_layer_color_cache.bump_epoch();
                g_tl_scroll_cache.bump_epoch();
            } else if ((mm == WM_LBUTTONDOWN || mm == WM_LBUTTONUP ||
                        mm == 0x0246u /*WM_POINTERDOWN*/ || mm == 0x0247u /*WM_POINTERUP*/) &&
                       !(is_space_held && msg->hwnd == canvas_h_cur) &&
                       !(msg->hwnd == canvas_h_cur &&
                         timeline_3d_state().is_active_brush_stroke(3000ULL) &&
                         [&]() noexcept {
                             const int32_t l = g_last_canvas_vp_rc[0].load(std::memory_order_relaxed);
                             const int32_t t = g_last_canvas_vp_rc[1].load(std::memory_order_relaxed);
                             const int32_t r = g_last_canvas_vp_rc[2].load(std::memory_order_relaxed);
                             const int32_t b = g_last_canvas_vp_rc[3].load(std::memory_order_relaxed);
                             if (r <= l || b <= t) return false;
                             POINT cpt = msg->pt;
                             return ScreenToClient(canvas_h_cur, &cpt) &&
                                    cpt.x >= l && cpt.x < r && cpt.y >= t && cpt.y < b;
                         }())) {
                g_guide_layer_cache.bump_epoch();
                g_tl_track_color_cache.bump_epoch();
                g_tl_find_track_cache.bump_epoch();
                g_tl_layer_color_cache.bump_epoch();
                g_tl_scroll_cache.bump_epoch();
            }
            if (mm == WM_LBUTTONUP || mm == WM_NCLBUTTONUP || mm == WM_CAPTURECHANGED || mm == WM_CANCELMODE) {
                g_fast_canvas_pool.set_brush_warm(false);
            } else if (mm == WM_KEYDOWN || mm == WM_SYSKEYDOWN) {
                const WPARAM vk = msg->wParam;
                if (vk != VK_SPACE && vk != VK_CONTROL && vk != VK_LCONTROL && vk != VK_RCONTROL &&
                    vk != VK_SHIFT && vk != VK_LSHIFT && vk != VK_RSHIFT &&
                    vk != VK_MENU && vk != VK_LMENU && vk != VK_RMENU) {
                    g_guide_layer_cache.bump_epoch();
                    g_tl_track_color_cache.bump_epoch();
                    g_tl_find_track_cache.bump_epoch();
                    g_tl_layer_color_cache.bump_epoch();
                    g_tl_scroll_cache.bump_epoch();
                }
            }
        }
        g_cur_dispatch_msg.store(mm, std::memory_order_relaxed);
        if (mm != WM_PAINT) {
            // Issue #111 P1-2: always clear per-paint TLS latches outside WM_PAINT (even after
            // synchronous UpdateWindow/RedrawWindow where tl_rf.active was false).
            tl_gpu_vp.active = false;
            tl_gpu_vp.is_playback_lease = false;
            tl_gp_expect_settle_blit = false;
            if (g_gpu_playback.has_pending_settle_detach()) {
                if (g_gpu_playback.flush_pending_settle_detach(g_d3d11_presenter)) {
                    g_blit_screen_epoch.fetch_add(1, std::memory_order_release);
                }
            }
            if (tl_rf.active) {
                tl_rf.active = false;
                tl_in_gpu_vp_cpu_frame = false;
                g_wmpaint_sampler.set_in_wmpaint(false);
                g_fast_canvas_pool.set_in_frame(false);
            }
        }
        if (GetCurrentThreadId() == g_canvas_blit_tid.load(std::memory_order_relaxed) &&
            (mm == WM_MOUSEMOVE || mm == 0x7FF0u || mm == 0x8002u)) {
            g_topdown_tracer.note_input_msg(mm, msg->pt.x, msg->pt.y);
        }
        // v3.7.37/41: Live input arrival cadence & idle wait_in vs proc_in split (UI thread only).
        // Exclude periodic 0x8002 VSync heartbeats from first_input so idle VSync pulses don't inflate proc_in!
        const bool is_drag_mouse = (mm == WM_MOUSEMOVE) &&
            (((msg->wParam & (MK_LBUTTON | MK_MBUTTON | MK_RBUTTON)) != 0) || tl_ui_space_dn);
        const bool is_wt_pkt   = (mm == 0x7FF0u);
        const bool is_ptr_upd  = (mm == 0x0245u);
        const bool is_msg_8002 = (mm == 0x8002u);
        if (is_drag_mouse || is_wt_pkt || is_ptr_upd || is_msg_8002) {
            static const uint64_t s_in_freq = []() noexcept {
                LARGE_INTEGER f{};
                QueryPerformanceFrequency(&f);
                return (f.QuadPart > 0) ? static_cast<uint64_t>(f.QuadPart) : 10000000ULL;
            }();
            const uint64_t iq = rb_qpc_now();
            if (is_drag_mouse) g_in_mouse_drag.note(iq, s_in_freq);
            if (is_wt_pkt)     g_in_wintab.note(iq, s_in_freq);
            if (is_ptr_upd)    g_in_ptr.note(iq, s_in_freq);
            if (is_msg_8002)   g_in_8002.note(iq, s_in_freq);
            if ((is_drag_mouse || is_wt_pkt || is_ptr_upd) &&
                g_pacer_first_dirty_qpc.load(std::memory_order_relaxed) == 0ULL) {
                uint64_t exp_i = 0ULL;
                if (g_pacer_first_input_qpc.compare_exchange_strong(exp_i, iq, std::memory_order_relaxed)) {
                    if (!timeline_3d_state().is_brush_down_active()) {
                        ULONG64 icyc = 0ULL;
                        QueryThreadCycleTime(GetCurrentThread(), &icyc);
                        g_pacer_first_input_cyc.store(icyc, std::memory_order_relaxed);
                    } else {
                        g_pacer_first_input_cyc.store(0ULL, std::memory_order_relaxed);
                    }
                }
                g_pacer_msgs_before_dirty.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    if (msg && msg->hwnd) {
        // v3.8.6: Cross-gen / off-UI-thread Stock Mode sync (handles Gen 0 INI reload cleanly on Gen N UI thread!)
        {
            const bool     live_now = g_live_enabled.load(std::memory_order_acquire);
            const uint64_t tog_now  = g_stats.toggle_count.load(std::memory_order_acquire);
            if (live_now != g_applied_ui_live_state || tog_now != g_applied_ui_toggle_count) {
                sync_all_ui_features_for_state_on_ui_thread(live_now, false);
            }
        }
        // v3.7.6: Advance per-HWND InvalidateRectCoalescer epoch on EVERY WM_PAINT so neither GDI nor D2D
        // UI windows can ever be throttled below the monitor refresh rate!
        if (msg->message == WM_PAINT) {
            g_inv_coalescer.bump_paint_epoch_for(msg->hwnd);
            if (msg->hwnd == reinterpret_cast<HWND>(g_canvas_last_blit_hwnd.load(std::memory_order_relaxed))) {
                LARGE_INTEGER li{};
                QueryPerformanceCounter(&li);
                const uint64_t q = static_cast<uint64_t>(li.QuadPart);
                g_pacer_wmpaint_entry_qpc.store(q, std::memory_order_relaxed);
                g_pacer_last_paint_start_qpc.store(q, std::memory_order_relaxed);
                g_pacer_dirty_pending.store(false, std::memory_order_release);
                {
                    static const uint64_t s_wp_freq = []() noexcept {
                        LARGE_INTEGER f{};
                        QueryPerformanceFrequency(&f);
                        return (f.QuadPart > 0) ? static_cast<uint64_t>(f.QuadPart) : 10000000ULL;
                    }();
                    g_slow_pin_rec.note_paint_enter(q, s_wp_freq, false);
                }
                tl_rf.begin(q, g_stats.comp_cache_hits.load(std::memory_order_relaxed),
                               g_stats.comp_cache_misses.load(std::memory_order_relaxed),
                               timeline_3d_state().is_brush_down_active());
                g_wmpaint_sampler.set_in_wmpaint(true);
                g_fast_canvas_pool.set_in_frame(true);
            }
        } else if (msg->message == WM_ACTIVATEAPP || msg->message == WM_SETFOCUS || msg->message == WM_KILLFOCUS) {
            if (msg->message == WM_SETFOCUS || (msg->message == WM_ACTIVATEAPP && msg->wParam != 0)) {
                note_interactive_activity();
            }
            fg_timer_refresh_throttled(true);
        } else if (msg->message == WM_MOUSEMOVE || msg->message == WM_LBUTTONDOWN || msg->message == WM_MOUSEWHEEL ||
                   msg->message == WM_MOUSEHWHEEL || msg->message == WM_KEYDOWN || msg->message == 0x7FF0u || msg->message == 0x0246u) {
            if (msg->message == WM_MOUSEWHEEL || msg->message == WM_MOUSEHWHEEL) {
                const D3D11FlipRect sc = g_gpu_playback.last_scope_rect();
                HWND main_h = reinterpret_cast<HWND>(g_canvas_last_blit_hwnd.load(std::memory_order_relaxed));
                bool in_canvas = sc.empty();
                if (!in_canvas && main_h && IsWindow(main_h)) {
                    POINT pt = msg->pt;
                    if (ScreenToClient(main_h, &pt)) {
                        in_canvas = (pt.x >= sc.x0 && pt.x < sc.x1 && pt.y >= sc.y0 && pt.y < sc.y1);
                    }
                }
                if (in_canvas) {
                    g_gpu_last_wheel_zoom_ms.store(GetTickCount64(), std::memory_order_relaxed);
                }
            }
            note_interactive_activity();
            fg_timer_refresh_throttled(false);
        }
        // Lightweight UI-thread interactive Engine 82 settle check (~1 ns relaxed atomic when idle!)
        if (g_gpu_playback.has_interactive_lease()) {
            const uint64_t now_i = GetTickCount64();
            const bool full_flip_i = g_live_enabled.load(std::memory_order_relaxed) &&
                                     g_cfg_ext.exp_viewport_d3d11_flip && g_cfg.accel_screen_blit_mt;
            const HWND main_ch = reinterpret_cast<HWND>(g_canvas_last_blit_hwnd.load(std::memory_order_relaxed));
            const bool brush_down_i = timeline_3d_state().is_brush_down_active();
            if (!full_flip_i && brush_down_i && !g_playback_scrub.is_dragging() &&
                !timeline_3d_state().lmb_scrub_hold.load(std::memory_order_relaxed)) {
                if (main_ch && g_vblank_dirty_pacer.has_pending()) {
                    flush_vblank_deferred_to_hwnd(main_ch, false);
                }
                g_gpu_playback.force_immediate_settle(g_d3d11_presenter, main_ch);
            }
            const bool held_now =
                g_playback_scrub.is_dragging() ||
                timeline_3d_state().lmb_scrub_hold.load(std::memory_order_relaxed) ||
                ((tl_ui_space_dn && tl_ui_lmb_dn) || tl_ui_mmb_dn || g_smooth_viewport.is_animating()) ||
                (full_flip_i && brush_down_i);
            if (g_gpu_playback.on_interactive_idle_tick(now_i, held_now, g_d3d11_presenter, main_ch)) {
                g_blit_screen_epoch.fetch_add(1, std::memory_order_release);
            }
        }
        // Engine 83 PR 2: settle / watchdog heartbeat + settings poll, throttled to ~16 ms (thread timer covers idle).
        {
            static uint64_t s_e83_last_ms = 0ULL;
            const uint64_t now_e = GetTickCount64();
            if (now_e >= s_e83_last_ms + 16ULL) {
                s_e83_last_ms = now_e;
                e83_tick_from_msg(now_e);
            }
        }
        // Lightweight UI-thread idle VRAM reclaim check (throttled to once every 5s -> ~2ns fast-path!)
        {
            static uint64_t s_last_vram_reclaim_ms = 0ULL;
            const uint64_t now_r = GetTickCount64();
            if (now_r >= s_last_vram_reclaim_ms + 5000ULL) {
                s_last_vram_reclaim_ms = now_r;
                const bool mp = g_mem_pressure.under_pressure();
                const bool keep_d3d_dev = (g_cfg_ext.exp_viewport_d3d11_flip != 0);
                g_gpu_playback.maybe_reclaim_idle_vram(now_r, g_d3d11_presenter, mp, 45000ULL, keep_d3d_dev);
                g_gpu_bicubic.maybe_reclaim_idle_vram(now_r, mp);
            }
        }
        // v3.7.6: Run UI-thread LMB/Pen/Capture/Display state sync BEFORE Feature 8/10 early returns so
        // consumed WM_LBUTTONUP / WM_POINTERUP events NEVER leave lmb_down_hint, lmb_scrub_hold, or
        // Engine 57v2 GetCapture cache stale after lifting the mouse!
        if (msg->message == WM_LBUTTONDOWN || msg->message == 0x0246u /*WM_POINTERDOWN*/) {
            timeline_3d_state().set_lmb_hint(true);
            g_expanded_actions.clear_last_keydown_hint();
        } else if (msg->message == 0x7FF0u /*WT_PACKET*/) {
            timeline_3d_state().on_wintab_packet();
        } else if (msg->message == WM_RBUTTONDOWN) {
            g_expanded_actions.clear_last_keydown_hint();
        } else if (msg->message == WM_LBUTTONUP || msg->message == WM_NCLBUTTONUP || msg->message == 0x0247u /*WM_POINTERUP*/) {
            timeline_3d_state().set_lmb_hint(false);
        } else if (msg->message == WM_MOUSEMOVE) {
            timeline_3d_state().set_lmb_hint((msg->wParam & MK_LBUTTON) != 0);
        } else if (msg->message == WM_NCMOUSEMOVE) {
            notify_csp_cursor_changed();
        } else if (msg->message == WM_DISPLAYCHANGE || msg->message == 0x02E0u /*WM_DPICHANGED*/) {
            g_win_ink_cache.bump_display_epoch();
            g_tl_ui_turbo.reset_tracking();
        }
        if (msg->message == WM_LBUTTONUP || msg->message == WM_NCLBUTTONUP ||
            msg->message == 0x0247u /*WM_POINTERUP*/ || msg->message == WM_RBUTTONUP ||
            msg->message == WM_MBUTTONUP || msg->message == WM_CAPTURECHANGED ||
            msg->message == WM_CANCELMODE) {
            g_win_capture_gen.fetch_add(1, std::memory_order_relaxed);
            if (msg->message == WM_CAPTURECHANGED || msg->message == WM_CANCELMODE) {
                timeline_3d_state().set_lmb_hint(false);
                notify_csp_cursor_changed();
            }
            if (msg->message == WM_LBUTTONUP || msg->message == WM_NCLBUTTONUP ||
                msg->message == 0x0247u /*WM_POINTERUP*/ || msg->message == WM_MBUTTONUP ||
                msg->message == WM_CAPTURECHANGED || msg->message == WM_CANCELMODE) {
                g_gpu_vp_xform_active_until_ms.store(0ULL, std::memory_order_relaxed);
            }
            if (msg->message == WM_LBUTTONUP || msg->message == WM_NCLBUTTONUP ||
                msg->message == 0x0247u /*WM_POINTERUP*/ || msg->message == WM_CAPTURECHANGED ||
                msg->message == WM_CANCELMODE) {
                const bool was_scrub_hold =
                    timeline_3d_state().lmb_scrub_hold.exchange(false, std::memory_order_relaxed);
                if (was_scrub_hold &&
                    (msg->message == WM_LBUTTONUP || msg->message == WM_NCLBUTTONUP || msg->message == 0x0247u)) {
                    g_gpu_scrub_burst.arm_immediate(GetTickCount64(), 220ULL);
                }
            }
        }
        // Feature 12 (v3.7.0, Experimental): swallow stray Alt-release SC_KEYMENU after Alt+Click on timeline folder
        if (g_live_enabled.load(std::memory_order_relaxed) &&
            g_cfg_ext.feature_timeline_folder_click &&
            g_tl_folder_click.consume_post_alt_menu_msg(msg)) {
            return 1;
        }
        // Click-to-record Hotkey Picker capture in Settings Panel (must run before CSP shortcuts!)
        if (TurboFeaturesPanel::handle_hotkey_capture_msg(const_cast<MSG*>(msg))) {
            return 1;
        }
        // Never intercept global keyboard shortcuts while a CSP modal dialog (e.g. Shortcut Settings!)
        // has disabled the main CSP window so Shortcut Settings can capture any key cleanly!
        const bool is_key_msg = (msg->message == WM_KEYDOWN || msg->message == WM_SYSKEYDOWN);
        const bool csp_modal_key_blocked = is_key_msg && is_csp_modal_dialog_blocking_shortcuts(1u);
        // Feature 11 (v3.7.16): Actions+ Key State Triggers & Live Held-Key Tracker (Down / Hold / Up / Double-Tap)
        if (msg->message == WM_KEYDOWN || msg->message == WM_SYSKEYDOWN ||
            msg->message == WM_KEYUP   || msg->message == WM_SYSKEYUP   ||
            msg->message == WM_XBUTTONDOWN || msg->message == WM_XBUTTONUP ||
            (msg->message == WM_ACTIVATEAPP && msg->wParam == 0)) {
            if (GetCurrentThreadId() == g_canvas_blit_tid.load(std::memory_order_relaxed)) {
                g_tool_switch_trace.record_key(msg);
            }
            const bool allow_key_triggers =
                g_live_enabled.load(std::memory_order_relaxed) &&
                g_cfg_ext.feature_expanded_actions &&
                !csp_modal_key_blocked &&
                !is_csp_modal_dialog_blocking_shortcuts(1u);
            g_expanded_actions.on_pretranslate_key_msg(msg, allow_key_triggers);
        }
        // Customizable Master CSP-Turbo ON/OFF Toggle Hotkey (default Ctrl+Alt+Home)
        if (!csp_modal_key_blocked && g_cfg.enable_hotkey_toggle && match_configured_hotkey_msg(msg, g_cfg_ext.turbo_toggle_hotkey)) {
            g_cfg.toggle_vk = 0; // Ensure Gen-0 legacy background poller never double-toggles
            static uint64_t s_last_toggle_ms = 0;
            const uint64_t now_ms = GetTickCount64();
            if (now_ms - s_last_toggle_ms >= 150ULL) {
                s_last_toggle_ms = now_ms;
                const bool next_state = !g_live_enabled.load(std::memory_order_relaxed);
                const HWND hud_ch = reinterpret_cast<HWND>(g_canvas_last_blit_hwnd.load(std::memory_order_relaxed));
                // Set pill text BEFORE apply_live_toggle's RedrawWindow, then synchronously repaint
                // the top HUD band right after toggle so both Turbo ON (D3D11) and Turbo OFF (GDI)
                // update the pill immediately on the keystroke with zero window move needed!
                g_playback_scrub.show_brief_hud_message(
                    next_state ? L"CSP-Turbo: ON" : L"CSP-Turbo: OFF (Stock CSP)", 1400ULL, true, hud_ch, false);
                apply_live_toggle(next_state, true);
                g_playback_scrub.show_brief_hud_message(
                    next_state ? L"CSP-Turbo: ON" : L"CSP-Turbo: OFF (Stock CSP)", 1400ULL, true, hud_ch, true);
            }
            return 1;
        }
        // Customizable Canvas Render Refresh Hotkey (default Ctrl+Shift+Alt+R)
        if (!csp_modal_key_blocked && match_configured_hotkey_msg(msg, g_cfg_ext.refresh_canvas_hotkey)) {
            trigger_canvas_render_refresh();
            return 1;
        }
        // v3.8.6 FIX: NEVER gate fresh UI clicks, wheel, mouseleave, or button-up hover moves behind
        // is_active_brush_stroke(400ULL) (which also tripped falsely on MT UI PWOffscreen repaints!).
        // Only bypass overlay hit-testing during an ACTUAL active brush drag stroke (pen/LMB down).
        const bool is_click_or_release_msg =
            (msg->message == WM_LBUTTONDOWN || msg->message == WM_LBUTTONDBLCLK ||
             msg->message == WM_LBUTTONUP   || msg->message == WM_RBUTTONDOWN   ||
             msg->message == WM_MOUSEWHEEL  || msg->message == WM_MOUSELEAVE    ||
             msg->message == WM_CAPTURECHANGED ||
             msg->message == 0x0246u /*WM_POINTERDOWN*/ || msg->message == 0x0247u /*WM_POINTERUP*/);
        const bool on_ui_tid_ovr =
            (GetCurrentThreadId() == g_canvas_blit_tid.load(std::memory_order_relaxed));
        const bool ui_pan_or_drag_held =
            on_ui_tid_ovr && (tl_ui_space_dn || tl_ui_mmb_dn || tl_ui_lmb_dn);
        const bool is_hover_move_no_btn =
            (msg->message == WM_MOUSEMOVE &&
             (msg->wParam & (MK_LBUTTON | MK_MBUTTON | MK_RBUTTON)) == 0 &&
             !(on_ui_tid_ovr && tl_ui_space_dn));
        const bool brush_stroke_physically_down =
            timeline_3d_state().is_brush_down_active();
        const bool overlay_skip_brush =
            !is_key_msg && !is_click_or_release_msg && !is_hover_move_no_btn &&
            (brush_stroke_physically_down || ui_pan_or_drag_held);

        // Feature 10 (v3.5.34, Experimental): Temporary Timeline Loop Points (hotkey + ruler handle drag)
        const bool temp_loop_skip_brush = overlay_skip_brush && !g_temp_loop.is_dragging();
        if (!csp_modal_key_blocked && !temp_loop_skip_brush && g_live_enabled.load(std::memory_order_relaxed) &&
            g_temp_loop.handle_pretranslate_msg(const_cast<MSG*>(msg), g_cfg, g_cfg_ext)) {
            return 1;
        }
        // Feature 15 (v3.8.4, Experimental): Command Bar Groups (switcher pill + dropdown + hotkeys)
        const bool cmdbar_skip_brush = overlay_skip_brush && !g_cmdbar_groups.is_menu_open();
        if (!cmdbar_skip_brush && g_live_enabled.load(std::memory_order_relaxed) &&
            g_cmdbar_groups.handle_pretranslate_msg(const_cast<MSG*>(msg), current_cmdbar_groups_cfg(), csp_modal_key_blocked)) {
            return 1;
        }
        // Feature 16 (v3.8.5, Experimental): Per-Tool Brush Size Lock (lock icon hover/click + hotkey)
        if (!csp_modal_key_blocked && !overlay_skip_brush &&
            g_live_enabled.load(std::memory_order_relaxed) && g_cfg.enabled &&
            g_brush_size_lock.handle_pretranslate_msg(
                const_cast<MSG*>(msg), g_cfg_ext.exp_brush_size_lock,
                g_cfg_ext.tool_sounds_enabled, g_cfg_ext.brush_size_lock_hotkey)) {
            return 1;
        }
        // Feature 17 (Experimental): Side-by-Side Vertical Divider Drag-to-Resize (mouse + Windows Ink + Wintab)
        const bool vpanel_skip_brush = overlay_skip_brush && !g_vertical_panel_dock.is_dragging_divider();
        if (!csp_modal_key_blocked && !vpanel_skip_brush &&
            g_live_enabled.load(std::memory_order_relaxed) && g_cfg.enabled &&
            g_vertical_panel_dock.handle_pretranslate_msg(
                const_cast<MSG*>(msg), g_cfg_ext.exp_vertical_panel_dock != 0)) {
            return 1;
        }
        // Feature 8 & 8b (Experimental): Playback Mouse Clicks & Scrubbing on canvas
        if (g_live_enabled.load(std::memory_order_relaxed) &&
            g_playback_scrub.handle_pretranslate_msg(const_cast<MSG*>(msg), g_cfg, g_cfg_ext, g_features_panel.panel_hwnd())) {
            return 1;
        }
        // Feature 14 (v3.7.65, Experimental): Smart Fill Interactive Leak Dam / Let Through / Retro-Active Unfill
        if (!csp_modal_key_blocked && g_live_enabled.load(std::memory_order_relaxed) &&
            g_smart_fill.has_active_session()) {
            const HWND sf_ch = reinterpret_cast<HWND>(g_canvas_last_blit_hwnd.load(std::memory_order_relaxed));
            if (g_smart_fill.handle_pretranslate_msg(msg, sf_ch, g_cfg, g_cfg_ext)) {
                return 1;
            }
        }
        // Feature 9 (v3.5.30, Experimental): Redo Recovery hotkey (default Ctrl+Shift+Alt+Z)
        if (is_key_msg && !csp_modal_key_blocked && g_live_enabled.load(std::memory_order_relaxed) &&
            g_redo_recovery.handle_pretranslate_msg(const_cast<MSG*>(msg), g_cfg.enabled, g_cfg_ext, resolve_csp_owner_hwnd())) {
            return 1;
        }
        // v3.7.27: Check lmb_scrub_hold FIRST (false 99.99% of time!) before any GetAsyncKeyState
        // kernel syscalls -> eliminates 2-3 win32k syscalls on EVERY brush drag move event!
        if (timeline_3d_state().lmb_scrub_hold.load(std::memory_order_relaxed) &&
            g_live_enabled.load(std::memory_order_relaxed) &&
            (g_stats.playback_active_timers.load(std::memory_order_relaxed) == 0) &&
            !g_playback_scrub.is_dragging() &&
            ((msg->message == WM_MOUSEMOVE && ((msg->wParam & MK_LBUTTON) != 0)) ||
             (msg->message == 0x0245u && (GetAsyncKeyState(VK_LBUTTON) < 0))) &&
            ((GetAsyncKeyState(VK_SPACE) & 0x8000) == 0) &&
            ((GetAsyncKeyState(VK_MBUTTON) & 0x8000) == 0)) {
            // Engine 59v4 (v3.5.49): Zero-Lag Live-Cursor Snap + Immediate Paint Timeline Scrub Coalescer!
            // 1) Coalesce stale WM_MOUSEMOVE / WM_POINTERUPDATE when a newer move is already queued.
            MSG up_msg{};
            MSG newer{};
            const bool no_up = (PeekMessageW(&up_msg, msg->hwnd, WM_LBUTTONUP, WM_LBUTTONUP, PM_NOREMOVE) == 0) &&
                               (PeekMessageW(&up_msg, msg->hwnd, 0x0247u, 0x0247u, PM_NOREMOVE) == 0); // WM_POINTERUP
            if (no_up) {
                if (msg->message == WM_MOUSEMOVE &&
                    PeekMessageW(&newer, msg->hwnd, WM_MOUSEMOVE, WM_MOUSEMOVE, PM_NOREMOVE) &&
                    ((newer.wParam & MK_LBUTTON) != 0)) {
                    return 1;
                }
                if (msg->message == 0x0245u &&
                    PeekMessageW(&newer, msg->hwnd, 0x0245u, 0x0245u, PM_NOREMOVE)) {
                    return 1;
                }
                // 2) Live-Cursor Snap (eliminates 1-frame mouse trail behind fast drags!):
                //    Overwrite stale queued WM_MOUSEMOVE coordinates with exact live GetCursorPos()
                //    so the playhead jumps straight under the mouse cursor with 0 px lag!
                if (msg->message == WM_MOUSEMOVE && msg->hwnd && GetCapture() == msg->hwnd) {
                    POINT scr_pt{};
                    if (GetCursorPos(&scr_pt)) {
                        POINT cli_pt = scr_pt;
                        if (ScreenToClient(msg->hwnd, &cli_pt) &&
                            cli_pt.x >= -32768 && cli_pt.x <= 32767 &&
                            cli_pt.y >= -32768 && cli_pt.y <= 32767) {
                            auto* mmsg   = const_cast<MSG*>(msg);
                            mmsg->pt     = scr_pt;
                            mmsg->lParam = MAKELPARAM(static_cast<int16_t>(cli_pt.x), static_cast<int16_t>(cli_pt.y));
                        }
                    }
                }
            }
            // 3) Run the snapped scrub move, then immediately flush pending WM_PAINTs (bypassing
            //    Win32 WM_PAINT starvation!) so the canvas + playhead present immediately on this frame!
            const int32_t scrub_res = g_orig_pretranslate_msg(msg);
            static thread_local bool t_in_scrub_paint_pump = false;
            if (!t_in_scrub_paint_pump) {
                MSG pm{};
                t_in_scrub_paint_pump = true;
                for (int k = 0; k < 4; ++k) {
                    if (!WmTimerStarvationGuard::peek_msg_remove_preserve_quit(&pm, nullptr, WM_PAINT, WM_PAINT)) break;
                    DispatchMessageW(&pm);
                }
                t_in_scrub_paint_pump = false;
            }
            return scrub_res;
        } else if (msg->message >= WM_KEYFIRST && msg->message <= WM_KEYLAST) {
            if (g_features_panel.is_child_edit_hwnd(msg->hwnd)) {
                if (msg->message == WM_KEYDOWN && (msg->wParam == VK_ESCAPE || msg->wParam == VK_RETURN)) {
                    g_features_panel.return_focus_to_host();
                    return 1;
                }
                return 0; // Deliver directly to TranslateMessage + DispatchMessageW (bypass CSP shortcuts!)
            }
            if (is_csp_turbo_text_input_hwnd(msg->hwnd)) {
                return 0; // Universal guard: ANY EDIT/RichEdit inside ANY CSPTurbo* window bypasses CSP shortcuts!
            }
            if (g_expanded_actions.is_studio_hwnd(msg->hwnd) && msg->message == WM_KEYDOWN) {
                const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
                if (msg->wParam == VK_F2 ||
                    (ctrl && (msg->wParam == 'Z' || msg->wParam == 'Y' || msg->wParam == 'D'))) {
                    return 0; // Deliver Studio Undo/Redo/Duplicate/Rename directly instead of CSP canvas undo!
                }
            }
        }
    }
    const int32_t res = g_orig_pretranslate_msg(msg);
    if (msg) {
        // Feature 13 (v3.7.31/v3.7.32, Experimental): Timeline <-> Layer Cel Selection Parity
        // CRITICAL (v3.7.32): PreTranslateMessage runs BEFORE DispatchMessageW(msg)!
        // For Timeline marquee drag-select (PWTimeLineView::OnLButtonUp @ 0x1432BD2A0 -> 0x142BBAA10)
        // and clip/range selection (0x142BB9A50 / 0x142BBA260), CSP commits Timeline selection INSIDE
        // DispatchMessageW(WM_LBUTTONUP / WM_LBUTTONDOWN)! Therefore we MUST schedule parity sync
        // POST-DISPATCH via coalesced PostMessageW(msg_hwnd_, kMsgSyncTimelineParity) + 1-shot safety timer!
        const bool parity_on =
            g_live_enabled.load(std::memory_order_relaxed) &&
            g_cfg_ext.exp_timeline_layer_sel_parity;
        static bool s_prev_parity_on = false;
        if (!parity_on) {
            if (s_prev_parity_on) {
                s_prev_parity_on = false;
                g_expanded_actions.schedule_timeline_parity_sync(false);
            }
        } else if (!timeline_3d_state().is_active_brush_stroke(400ULL)) {
            s_prev_parity_on = true;
            const UINT m = msg->message;
            const HWND canvas_h  = g_playback_scrub.get_canvas_hwnd();
            const HWND blit_h    = reinterpret_cast<HWND>(g_canvas_last_blit_hwnd.load(std::memory_order_relaxed));
            const bool is_canvas = (canvas_h && msg->hwnd == canvas_h) || (blit_h && msg->hwnd == blit_h);
            const bool non_canvas = !is_canvas;
            const bool is_non_canvas_down =
                non_canvas && (m == WM_LBUTTONDOWN || m == 0x0246u /*WM_POINTERDOWN*/);
            const bool is_non_canvas_up =
                non_canvas && (m == WM_LBUTTONUP || m == WM_NCLBUTTONUP || m == 0x0247u /*WM_POINTERUP*/);
            const bool is_key_nav =
                (m == WM_KEYUP || m == WM_SYSKEYUP ||
                 (m == WM_KEYDOWN && (msg->wParam == VK_LEFT || msg->wParam == VK_RIGHT ||
                                      msg->wParam == VK_UP   || msg->wParam == VK_DOWN)));
            const bool pt_near_tl = !g_temp_loop.has_screen_timeline_rect() ||
                                    g_temp_loop.is_screen_pt_near_timeline(msg->pt, 48);
            const bool is_non_canvas_drag =
                non_canvas && pt_near_tl &&
                ((m == WM_MOUSEMOVE && ((msg->wParam & MK_LBUTTON) != 0)) || m == 0x0245u /*WM_POINTERUPDATE*/);
            if (is_non_canvas_down) {
                // Any new click down clears stale reconcile window so manual Layer Palette clicks are never fought!
                g_expanded_actions.on_timeline_parity_pointer_down();
                if (pt_near_tl) {
                    g_expanded_actions.schedule_timeline_parity_sync(true, false);
                }
            } else if ((is_non_canvas_up && pt_near_tl) || is_key_nav) {
                g_expanded_actions.schedule_timeline_parity_sync(true, true /*arm_followup*/, 55u);
            } else if (is_non_canvas_drag) {
                static uint64_t s_last_drag_sync_ms = 0;
                const uint64_t now_ms = GetTickCount64();
                if (now_ms - s_last_drag_sync_ms >= 45ULL) {
                    s_last_drag_sync_ms = now_ms;
                    g_expanded_actions.schedule_timeline_parity_sync(true, false);
                }
            } else if (m == 0x7FF0u /*WT_PACKET*/ && non_canvas && pt_near_tl) {
                // Wintab stylus pen drag support on Timeline with ZERO WindowFromPoint/GetCursorPos overhead on canvas!
                static uint64_t s_last_wt_sync_ms = 0;
                const uint64_t now_ms = GetTickCount64();
                if (now_ms - s_last_wt_sync_ms >= 50ULL) {
                    s_last_wt_sync_ms = now_ms;
                    if (g_temp_loop.has_screen_timeline_rect()) {
                        g_expanded_actions.schedule_timeline_parity_sync(true, true /*arm_followup*/, 65u);
                    } else {
                        POINT pt{};
                        HWND under = GetCursorPos(&pt) ? WindowFromPoint(pt) : nullptr;
                        const bool over_canvas = (canvas_h && under && (under == canvas_h || IsChild(canvas_h, under)));
                        if (!over_canvas) {
                            g_expanded_actions.schedule_timeline_parity_sync(true, true /*arm_followup*/, 65u);
                        }
                    }
                }
            }
        }
    }
    // Engine 69v5 (v3.7.49): Verified all 3 CSP callers of PreTranslateMessage (0x1B3EAC1, 0x1B3EBC3, 0x1B41BD9)
    // execute `if (!PreTranslateMessage(&msg)) { TranslateMessage(&msg); DispatchMessageW(&msg); }`.
    // When res == 0 on top-level UI loop, dispatch HERE and flush Engine 69v5 strictly POST-DISPATCH, then return 1!
    if (res == 0 && msg &&
        g_live_enabled.load(std::memory_order_relaxed) &&
        g_cfg_ext.exp_viewport_120fps_pacer &&
        GetCurrentThreadId() == g_canvas_blit_tid.load(std::memory_order_relaxed)) {
        const UINT dm = msg->message;
        const bool safe_msg =
            dm != WM_PAINT && dm != WM_NCPAINT && dm != WM_ERASEBKGND &&
            dm != WM_KEYDOWN && dm != WM_SYSKEYDOWN && dm != WM_KEYUP && dm != WM_SYSKEYUP && dm != WM_CHAR &&
            dm != WM_QUIT && dm != WM_CLOSE && dm != WM_DESTROY && dm != WM_NCDESTROY;
        const bool active_pan_zoom_e69 =
            !timeline_3d_state().is_brush_down_active() &&
            ((tl_ui_space_dn && tl_ui_lmb_dn) || tl_ui_mmb_dn || g_smooth_viewport.is_animating() ||
             (GetTickCount64() <= g_gpu_vp_xform_active_until_ms.load(std::memory_order_relaxed)));
        const bool worth_post =
            safe_msg &&
            active_pan_zoom_e69 &&
            (g_pacer_dirty_pending.load(std::memory_order_relaxed) ||
             g_vblank_dirty_pacer.has_pending() ||
             dm == WM_MOUSEMOVE || dm == 0x7FF0u || dm == 0x8002u ||
             dm == WM_MOUSEWHEEL || dm == WM_MOUSEHWHEEL);
        static thread_local int tl_e69_disp_depth = 0;
        if (worth_post && tl_e69_disp_depth == 0) {
            ++tl_e69_disp_depth;
            const uint64_t disp_q0 = rb_qpc_now();
            ULONG64 disp_c0 = 0ULL;
            QueryThreadCycleTime(GetCurrentThread(), &disp_c0);
            TranslateMessage(msg);
            DispatchMessageW(msg);
            const uint64_t disp_q1 = rb_qpc_now();
            const uint64_t disp_us = (disp_q1 > disp_q0) ? rb_qpc_to_us(disp_q1 - disp_q0) : 0ULL;
            if (disp_us >= FreezeSpikeRing::kThresholdUs) {
                ULONG64 disp_c1 = 0ULL;
                QueryThreadCycleTime(GetCurrentThread(), &disp_c1);
                const uint64_t cpu_us = (disp_c1 > disp_c0) ? ((disp_c1 - disp_c0) / 4500ULL) : 0ULL;
                g_freeze_spikes.record(GetTickCount64(), msg->message,
                    static_cast<uintptr_t>(msg->wParam), reinterpret_cast<uintptr_t>(msg->hwnd),
                    disp_us, cpu_us, 1u);
            }
            --tl_e69_disp_depth;
            e69_maybe_flush_after_dispatch(msg, true);
            tl_prev_msg_id      = msg->message;
            tl_prev_msg_wp      = msg->wParam;
            tl_prev_msg_hwnd    = msg->hwnd;
            tl_prev_msg_end_qpc = rb_qpc_now();
            if (!timeline_3d_state().is_brush_down_active()) {
                QueryThreadCycleTime(GetCurrentThread(), &tl_prev_msg_end_cyc);
            } else {
                tl_prev_msg_end_cyc = 0ULL;
            }
            return 1;
        }
    }
    if (msg && GetCurrentThreadId() == g_canvas_blit_tid.load(std::memory_order_relaxed)) {
        tl_prev_msg_id      = msg->message;
        tl_prev_msg_wp      = msg->wParam;
        tl_prev_msg_hwnd    = msg->hwnd;
        tl_prev_msg_end_qpc = rb_qpc_now();
        if (!timeline_3d_state().is_brush_down_active()) {
            QueryThreadCycleTime(GetCurrentThread(), &tl_prev_msg_end_cyc);
        } else {
            tl_prev_msg_end_cyc = 0ULL;
        }
    }
    return res;
}

// Engine 69v5 (v3.7.48, Experimental): Post-Dispatch Hardware-VBlank Phase-Locked Paint Pacer
// Runs AFTER USER32!DispatchMessageW(msg) returns (strictly top-level, never pre-dispatch!):
//   1. Processes the incoming WM_MOUSEMOVE / WT_PACKET FIRST so UpdateWindow paints the FRESH
//      viewport coordinate immediately (eliminating 100% of 1-frame-stale inM=0 ghost frames!).
//   2. Drains back-to-back queued WM_MOUSEMOVE/WT_PACKET bursts (up to 8) before painting so
//      only the latest cursor sample is rasterized.
//   3. Phase-locks directly to the monitor's hardware VBlank QPC (DXGI fs.SyncQPCTime) so every
//      present starts right after VBlank and finishes with full headroom before DWM latches!
static void e69_maybe_flush_after_dispatch(const MSG* msg, bool from_post_dispatch) noexcept {
    if (!msg ||
        (!g_pacer_dirty_pending.load(std::memory_order_acquire) && !g_vblank_dirty_pacer.has_pending()) ||
        !g_live_enabled.load(std::memory_order_relaxed) ||
        !g_cfg_ext.exp_viewport_120fps_pacer ||
        (g_stats.playback_active_timers.load(std::memory_order_relaxed) != 0) ||
        g_playback_scrub.is_dragging() ||
        timeline_3d_state().lmb_scrub_hold.load(std::memory_order_relaxed) ||
        t_in_composite_or_3d != 0 || t_in_pure_ui_overlay_op != 0 || tl_rf.active) {
        return;
    }
    const UINT pm_id = msg->message;
    // Engine 69v6 (v3.7.64): NEVER force synchronous UpdateWindow() during brush drawing, hover,
    // or WM_TIMER! Live telemetry showed E69P accounted for 7/8 >=50ms freeze spikes (65-80ms)
    // and added stylus lag; let Win32 native WM_PAINT + Engine 71 (0.17ms brush / 1.44ms full)
    // handle drawing with zero extra latency, and restrict E69 strictly to active pan/zoom drags.
    const bool active_pan_zoom =
        !timeline_3d_state().is_brush_down_active() &&
        ((tl_ui_space_dn && tl_ui_lmb_dn) || tl_ui_mmb_dn || g_smooth_viewport.is_animating() ||
         (GetTickCount64() <= g_gpu_vp_xform_active_until_ms.load(std::memory_order_relaxed)));
    if (!WmTimerStarvationGuard::e69_should_pace_message(active_pan_zoom, pm_id)) {
        return;
    }
    static thread_local uint32_t tl_e69_drain_skips = 0;
    if (tl_in_e69_flush || GetCurrentThreadId() != g_canvas_blit_tid.load(std::memory_order_relaxed)) {
        return;
    }
    const HWND ch = reinterpret_cast<HWND>(g_canvas_last_blit_hwnd.load(std::memory_order_relaxed));
    if (!ch) return;

    static int64_t s_e69_qpc_freq = []() noexcept {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return (f.QuadPart > 0) ? f.QuadPart : 10000000LL;
    }();
    LARGE_INTEGER now_li{};
    QueryPerformanceCounter(&now_li);
    const uint64_t now_q = static_cast<uint64_t>(now_li.QuadPart);
    const uint64_t ps_q  = g_pacer_last_paint_start_qpc.load(std::memory_order_relaxed);
    const uint64_t pe_q  = g_pacer_last_paint_end_qpc.load(std::memory_order_relaxed);
    const uint64_t since_start_us = (ps_q > 0 && now_q > ps_q)
        ? (((now_q - ps_q) * 1000000ULL) / static_cast<uint64_t>(s_e69_qpc_freq))
        : 100000ULL;
    const uint64_t since_end_us = (pe_q > 0 && now_q > pe_q)
        ? (((now_q - pe_q) * 1000000ULL) / static_cast<uint64_t>(s_e69_qpc_freq))
        : 100000ULL;
    const uint32_t mon_hz = clamp_monitor_refresh_hz(g_pacer_cached_mon_hz.load(std::memory_order_relaxed));
    const uint64_t period_us  = compute_vblank_pacer_period_us(mon_hz);
    const uint64_t period_qpc = static_cast<uint64_t>(s_e69_qpc_freq) / static_cast<uint64_t>(mon_hz);

    bool new_vblank_cycle = false;
    const uint64_t vbl_q = g_pacer_last_vblank_qpc.load(std::memory_order_relaxed);
    if (vbl_q > 0ULL && period_qpc > 0ULL && ps_q > 0ULL && now_q > ps_q) {
        const int64_t shift_qpc = (s_e69_qpc_freq * 400LL) / 1000000LL;
        const int64_t base_q    = static_cast<int64_t>(vbl_q) + shift_qpc;
        const int64_t cyc_now   = (static_cast<int64_t>(now_q) - base_q) / static_cast<int64_t>(period_qpc);
        const int64_t cyc_prev  = (static_cast<int64_t>(ps_q)  - base_q) / static_cast<int64_t>(period_qpc);
        new_vblank_cycle = (cyc_now > cyc_prev);
    }

    // v3.7.50: Missed-VBlank catch! If CSP's 0x8002 arrived <= 2.0ms ago right before WM_MOUSEMOVE,
    // flush immediately on the current VBlank instead of slipping 6-10ms to the next VBlank!
    const uint64_t last_82_q = g_pacer_last_8002_qpc.load(std::memory_order_relaxed);
    const bool recent_8002 = (last_82_q > 0ULL && now_q >= last_82_q &&
        (((now_q - last_82_q) * 1000000ULL) / static_cast<uint64_t>(s_e69_qpc_freq)) <= 2000ULL);
    const bool is_vblank_pulse = (pm_id == 0x8002u);
    const uint64_t vblank_target_us = (period_us > 2200ULL) ? (period_us - 1600ULL) : (period_us / 2ULL);
    const uint64_t fallback_us      = compute_vblank_fallback_us(mon_hz);
    const bool should_flush =
        ((is_vblank_pulse || new_vblank_cycle) && since_start_us >= vblank_target_us) ||
        (recent_8002 && since_start_us >= (period_us / 2ULL)) ||
        (since_start_us >= fallback_us);
    const bool will_flush = should_flush && since_end_us >= 250ULL &&
        !is_csp_modal_dialog_blocking_shortcuts(0u);
    if (!will_flush) {
        g_slow_pin_rec.note_e69(now_q, static_cast<uint64_t>(s_e69_qpc_freq),
            pm_id, since_start_us, since_end_us, vblank_target_us, should_flush, false);
        return;
    }

    // v3.7.61 FIX: NEVER block in UpdateWindow/Present1 while WT_PACKET / WM_MOUSEMOVE / pen-up /
    // keyboard messages are already queued! On a 60Hz-paced DWM flip queue (16.67ms Present1),
    // 250Hz WT_PACKET arrives at 4+ packets/frame; refusing to drain them causes an unbounded
    // Wintab queue backlog (no drawing while pen is down, then delayed slow-motion drawing after
    // pen lift!). Drain up to 64 already-queued input packets (~0.05ms each) so queue depth stays 0!
    if (from_post_dispatch) {
        if (g_wm_timer_guard.needs_immediate_undo_pump(rb_now_us())) {
            ++tl_e69_drain_skips;
            g_e69_drain_skips_total.fetch_add(1, std::memory_order_relaxed);
            g_slow_pin_rec.note_e69(now_q, static_cast<uint64_t>(s_e69_qpc_freq),
                pm_id, since_start_us, since_end_us, vblank_target_us, should_flush, false);
            return;
        }
        MSG pk{};
        if (PeekMessageW(&pk, nullptr, WM_QUIT, WM_QUIT, PM_NOREMOVE) && pk.message == WM_QUIT) {
            return;
        }
        if (WmTimerStarvationGuard::peek_msg_present_ignore_quit(nullptr, WM_LBUTTONUP, WM_LBUTTONUP) ||
            WmTimerStarvationGuard::peek_msg_present_ignore_quit(nullptr, 0x0247u, 0x0247u) ||
            WmTimerStarvationGuard::peek_msg_present_ignore_quit(nullptr, WM_MBUTTONUP, WM_MBUTTONUP) ||
            WmTimerStarvationGuard::peek_msg_present_ignore_quit(nullptr, WM_KEYFIRST, WM_KEYLAST)) {
            ++tl_e69_drain_skips;
            g_e69_drain_skips_total.fetch_add(1, std::memory_order_relaxed);
            g_slow_pin_rec.note_e69(now_q, static_cast<uint64_t>(s_e69_qpc_freq),
                pm_id, since_start_us, since_end_us, vblank_target_us, should_flush, false);
            return;
        }
        if (WmTimerStarvationGuard::e69_should_drain_skip(tl_e69_drain_skips) &&
            (WmTimerStarvationGuard::peek_msg_present_ignore_quit(nullptr, 0x7FF0u, 0x7FF0u) ||
             WmTimerStarvationGuard::peek_msg_present_ignore_quit(nullptr, WM_MOUSEMOVE, WM_MOUSEMOVE) ||
             WmTimerStarvationGuard::peek_msg_present_ignore_quit(nullptr, 0x0245u, 0x0245u))) {
            ++tl_e69_drain_skips;
            g_e69_drain_skips_total.fetch_add(1, std::memory_order_relaxed);
            g_slow_pin_rec.note_e69(now_q, static_cast<uint64_t>(s_e69_qpc_freq),
                pm_id, since_start_us, since_end_us, vblank_target_us, should_flush, false);
            return;
        }
    }

    tl_e69_drain_skips = 0u;
    g_slow_pin_rec.note_e69(now_q, static_cast<uint64_t>(s_e69_qpc_freq),
        pm_id, since_start_us, since_end_us, vblank_target_us, should_flush, true);
    g_pacer_dirty_pending.store(false, std::memory_order_release);
    flush_vblank_deferred_to_hwnd(ch, is_vblank_pulse || new_vblank_cycle);
    if (IsWindow(ch) && IsWindowVisible(ch) && GetUpdateRect(ch, nullptr, FALSE)) {
        g_pacer_wmpaint_entry_qpc.store(now_q, std::memory_order_relaxed);
        g_pacer_last_paint_start_qpc.store(now_q, std::memory_order_relaxed);
        g_slow_pin_rec.note_paint_enter(now_q, static_cast<uint64_t>(s_e69_qpc_freq), true);
        tl_rf.begin(now_q, g_stats.comp_cache_hits.load(std::memory_order_relaxed),
                           g_stats.comp_cache_misses.load(std::memory_order_relaxed));
        tl_e69_paint_active = true;
        g_wmpaint_sampler.set_in_wmpaint(true);
        g_fast_canvas_pool.set_in_frame(true);
        tl_in_e69_flush = true;
        ULONG64 up_c0 = 0ULL;
        QueryThreadCycleTime(GetCurrentThread(), &up_c0);
        UpdateWindow(ch);
        tl_in_e69_flush = false;
        g_fast_canvas_pool.set_in_frame(false);
        g_wmpaint_sampler.set_in_wmpaint(false);
        tl_e69_paint_active = false;
        tl_rf.active = false;
        LARGE_INTEGER end_li{};
        QueryPerformanceCounter(&end_li);
        const uint64_t dur_us = (end_li.QuadPart > now_li.QuadPart)
            ? static_cast<uint64_t>(((end_li.QuadPart - now_li.QuadPart) * 1000000LL) / s_e69_qpc_freq)
            : 0ULL;
        if (dur_us >= FreezeSpikeRing::kThresholdUs) {
            ULONG64 up_c1 = 0ULL;
            QueryThreadCycleTime(GetCurrentThread(), &up_c1);
            const uint64_t cpu_us = (up_c1 > up_c0) ? ((up_c1 - up_c0) / 4500ULL) : 0ULL;
            g_freeze_spikes.record(GetTickCount64(), WM_PAINT,
                static_cast<uintptr_t>(pm_id), reinterpret_cast<uintptr_t>(ch),
                dur_us, cpu_us, 2u);
        }
        g_e69_flushes.fetch_add(1, std::memory_order_relaxed);
        if (from_post_dispatch) g_e69_post_disp_flushes.fetch_add(1, std::memory_order_relaxed);
        g_e69_flush_us_sum.fetch_add(dur_us, std::memory_order_relaxed);
        if (pm_id >= WM_MOUSEFIRST && pm_id <= WM_MOUSELAST) g_e69_msg_mouse.fetch_add(1, std::memory_order_relaxed);
        else if (pm_id == 0x800Cu)                           g_e69_msg_800c.fetch_add(1, std::memory_order_relaxed);
        else if (pm_id >= 0x7FF0u && pm_id <= 0x7FFFu)       g_e69_msg_wintab.fetch_add(1, std::memory_order_relaxed);
        else if (pm_id >= 0x0245u && pm_id <= 0x024Eu)       g_e69_msg_ptr.fetch_add(1, std::memory_order_relaxed);
        else if (pm_id == WM_TIMER)                          g_e69_msg_timer.fetch_add(1, std::memory_order_relaxed);
        else {
            g_e69_msg_other.fetch_add(1, std::memory_order_relaxed);
            g_e69_last_other_msg.store(pm_id, std::memory_order_relaxed);
        }
    } else {
        g_e69_skipped_not_dirty.fetch_add(1, std::memory_order_relaxed);
    }
}

// ============================================================================
// ENGINE 56v2/v3 (ScopedLock::Ctor striping): REMOVED in v3.7.5 pending rework!
// Crash dump CLIPStudioPaint.exe.36988.dmp proved L1 (0x25AEF90) serializes
// 0x1423449F0's unsynchronized std::list at [folder+0x120] (double-free of
// 0x18-byte LFH nodes when size >= 100 -> 0xC0000374 STATUS_HEAP_CORRUPTION),
// as well as 0x14261B4B0 and MarkTileValid; L4a/L4b guard non-atomic flag writes.
// ============================================================================

// ============================================================================
// ENGINE 57v2 (v3.5.25): Zero-Syscall USER32!GetPropW + GetCapture IAT Cache
// Verified via PE IAT decode of 0x141B46000: calls GetCapture (0x1443ED668 ->
// NtUserGetThreadState = 77 samples!) + GetPropW (0x1443ED6F8 -> NtUserGetProp2 = 52 samples!).
// Eliminates BOTH syscall storms (~32% of playhead dragging!) on UI thread.
// ============================================================================
using GetPropWFn       = HANDLE(WINAPI*)(HWND, LPCWSTR);
using SetPropWFn       = BOOL(WINAPI*)(HWND, LPCWSTR, HANDLE);
using RemovePropWFn    = HANDLE(WINAPI*)(HWND, LPCWSTR);
using GetCaptureFn     = HWND(WINAPI*)(void);
using SetCaptureFn     = HWND(WINAPI*)(HWND);
using ReleaseCaptureFn = BOOL(WINAPI*)(void);
using DestroyWindowFn  = BOOL(WINAPI*)(HWND);

static GetPropWFn       g_orig_GetPropW       = nullptr;
static SetPropWFn       g_orig_SetPropW       = nullptr;
static RemovePropWFn    g_orig_RemovePropW    = nullptr;
static GetCaptureFn     g_orig_GetCapture     = nullptr;
static SetCaptureFn     g_orig_SetCapture     = nullptr;
static ReleaseCaptureFn g_orig_ReleaseCapture = nullptr;
static DestroyWindowFn  g_orig_DestroyWindow  = nullptr;

static inline uint64_t e57_qpc_now() noexcept {
    LARGE_INTEGER li{};
    QueryPerformanceCounter(&li);
    return static_cast<uint64_t>(li.QuadPart);
}
static inline uint64_t e57_qpc_freq() noexcept {
    static const uint64_t f = []() noexcept {
        LARGE_INTEGER li{};
        QueryPerformanceFrequency(&li);
        return li.QuadPart > 0 ? static_cast<uint64_t>(li.QuadPart) : 10000000ULL;
    }();
    return f;
}

static HANDLE WINAPI iat_GetPropW(HWND hWnd, LPCWSTR lpString) {
    const uintptr_t key_va = reinterpret_cast<uintptr_t>(lpString);
    const uint64_t  img_sz = g_sym_table.size_of_image() ? static_cast<uint64_t>(g_sym_table.size_of_image()) : 0x06800000ULL;
    if (hWnd && g_exe_base != 0 &&
        key_va >= g_exe_base && key_va < (g_exe_base + img_sz) &&
        g_live_enabled.load(std::memory_order_relaxed) && g_cfg.accel_win32_ui_guards &&
        GetCurrentThreadId() == g_ui_tid.load(std::memory_order_relaxed)) {
        struct PropEntry {
            HWND      hwnd;
            LPCWSTR   key;
            HANDLE    val;
            uint64_t  gen;
            uint64_t  qpc;
        };
        static PropEntry s_cache[64]{};
        const uint64_t now = e57_qpc_now();
        const uint64_t gen = g_win_prop_gen.load(std::memory_order_relaxed);
        const uint64_t ttl = e57_qpc_freq() / 20ULL; // 50 ms safety TTL
        const size_t idx = ((reinterpret_cast<uintptr_t>(hWnd) >> 2) ^ (key_va >> 4)) & 63u;
        PropEntry& e = s_cache[idx];
        if (e.hwnd == hWnd && e.key == lpString && e.gen == gen && (now - e.qpc) < ttl) {
            return e.val;
        }
        const HANDLE val = g_orig_GetPropW(hWnd, lpString);
        e.hwnd = hWnd;
        e.key  = lpString;
        e.val  = val;
        e.gen  = gen;
        e.qpc  = now;
        return val;
    }
    return g_orig_GetPropW(hWnd, lpString);
}

static BOOL WINAPI iat_SetPropW(HWND hWnd, LPCWSTR lpString, HANDLE hData) {
    g_win_prop_gen.fetch_add(1, std::memory_order_relaxed);
    return g_orig_SetPropW(hWnd, lpString, hData);
}

static HANDLE WINAPI iat_RemovePropW(HWND hWnd, LPCWSTR lpString) {
    g_win_prop_gen.fetch_add(1, std::memory_order_relaxed);
    return g_orig_RemovePropW(hWnd, lpString);
}

static HWND WINAPI iat_GetCapture() {
    if (g_live_enabled.load(std::memory_order_relaxed) && g_cfg.accel_win32_ui_guards &&
        GetCurrentThreadId() == g_ui_tid.load(std::memory_order_relaxed)) {
        static HWND     s_last_cap = nullptr;
        static uint64_t s_last_gen = 0;
        static uint64_t s_last_qpc = 0;
        const uint64_t now = e57_qpc_now();
        const uint64_t gen = g_win_capture_gen.load(std::memory_order_relaxed);
        const uint64_t ttl = e57_qpc_freq() / 500ULL; // 2 ms safety TTL
        if (s_last_gen == gen && (now - s_last_qpc) < ttl) {
            return s_last_cap;
        }
        const HWND h = g_orig_GetCapture();
        s_last_cap = h;
        s_last_gen = gen;
        s_last_qpc = now;
        return h;
    }
    return g_orig_GetCapture();
}

static HWND WINAPI iat_SetCapture(HWND hWnd) {
    g_win_capture_gen.fetch_add(1, std::memory_order_relaxed);
    return g_orig_SetCapture(hWnd);
}

static BOOL WINAPI iat_ReleaseCapture() {
    g_win_capture_gen.fetch_add(1, std::memory_order_relaxed);
    return g_orig_ReleaseCapture();
}

static BOOL WINAPI iat_DestroyWindow(HWND hWnd) {
    g_win_prop_gen.fetch_add(1, std::memory_order_relaxed);
    g_win_capture_gen.fetch_add(1, std::memory_order_relaxed);
    if (hWnd) {
        // P1-10: release every CompositionHost layer + target on this HWND (main frame or a floating
        // Timeline) BEFORE the original DestroyWindow.
        g_timeline_gpu.on_hwnd_destroy(hWnd);   // forget the lease without touching the dying window's views
        g_composition_host.on_hwnd_destroy(hWnd);
        if (hWnd == g_d3d11_presenter.active_hwnd()) {
            g_gpu_playback.release_all(g_d3d11_presenter, false);
            // P0-3: Canvas state only; the shared device goes only when no other layer / device user remains.
            g_d3d11_presenter.detach(D3D11FlipPresenter::AttachOwner::None, false);
            g_d3d11_presenter.shutdown_if_idle(false);
        }
        if (reinterpret_cast<uintptr_t>(hWnd) == g_canvas_last_blit_hwnd.load(std::memory_order_relaxed)) {
            g_canvas_last_blit_hwnd.store(0, std::memory_order_relaxed);
        }
    }
    return g_orig_DestroyWindow(hWnd);
}

static BOOL WINAPI iat_MoveWindow(
    HWND hWnd,
    int  X,
    int  Y,
    int  nWidth,
    int  nHeight,
    BOOL bRepaint
) {
    g_win_pt_cache.invalidate();
    g_temp_loop.invalidate_screen_rect();
    g_cmdbar_groups.invalidate_screen_rect();
    g_brush_size_lock.invalidate_screen_rect();
    if (g_live_enabled.load(std::memory_order_relaxed) && g_cfg.accel_win32_ui_guards) {
        return fast_move_window_iat(
            g_orig_MoveWindow, hWnd, X, Y, nWidth, nHeight, bRepaint, g_stats, g_cfg.enable_stats
        );
    }
    return g_orig_MoveWindow(hWnd, X, Y, nWidth, nHeight, bRepaint);
}

static BOOL WINAPI iat_EnumDisplayMonitors(
    HDC             hdc,
    LPCRECT         lprcClip,
    MONITORENUMPROC lpfnEnum,
    LPARAM          dwData
) {
    if (g_live_enabled.load(std::memory_order_relaxed) && g_cfg.accel_win32_ui_guards) {
        return fast_enum_display_monitors_iat(g_orig_EnumDisplayMonitors, hdc, lprcClip, lpfnEnum, dwData);
    }
    return g_orig_EnumDisplayMonitors(hdc, lprcClip, lpfnEnum, dwData);
}

// ============================================================================
// WAVE B (v3.7.3) DETOURS + LIGHTWEIGHT TELEMETRY SNAPSHOT (Gen-0 ABI Safe!)
// ============================================================================
static void write_wave_b_stats_file() noexcept {
    FILE* f = nullptr;
    paths::ensure_log_dir();
    if (_wfopen_s(&f, paths::wave_b_stats_path(), L"w") == 0 && f) {
        std::fprintf(f, "version=%s gen=%u\n", kTurboVersionStr, g_my_generation);
        std::fprintf(f, "e63a_brush_merge_avx2: calls=%llu pixels=%llu\n",
            static_cast<unsigned long long>(g_brush_merge_turbo.calls.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_brush_merge_turbo.pixels.load(std::memory_order_relaxed)));
        std::fprintf(f, "e63b_win_ink_cache: rect_hits=%llu rect_misses=%llu prop_hits=%llu prop_misses=%llu\n",
            static_cast<unsigned long long>(g_win_ink_cache.rect_hits.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_win_ink_cache.rect_misses.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_win_ink_cache.prop_hits.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_win_ink_cache.prop_misses.load(std::memory_order_relaxed)));
        std::fprintf(f, "e64_mipmap_avx2: calls=%llu out_pixels=%llu\n",
            static_cast<unsigned long long>(g_mipmap_turbo.calls.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_mipmap_turbo.out_pixels.load(std::memory_order_relaxed)));
        std::fprintf(f, "e65_timeline_strip: strip_hits=%llu full_fallbacks=%llu\n",
            static_cast<unsigned long long>(g_tl_ui_turbo.strip_hits.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_tl_ui_turbo.full_fallbacks.load(std::memory_order_relaxed)));
        {
            const TimelineGpuStats& e = g_timeline_gpu.stats();
            auto L = [](const std::atomic<uint64_t>& a) { return static_cast<unsigned long long>(a.load(std::memory_order_relaxed)); };
            std::fprintf(f, "e83_gpu_timeline: on=%d phase=%u leases=%llu presents=%llu ovl=%llu skip(r=%llu c=%llu) run(r=%llu c=%llu) harvest(r=%llu b=%llu drop=%llu) uploads(r=%llu b=%llu) settles=%llu finish=%llu resume=%llu watchdog=%llu teardown=%llu notify(s=%llu d=%llu q=%llu off=%llu dirty_or=0x%X d0e=%llu d4=%llu inv(d=%llu rk=%llu bk=%llu bc=%llu)) parity(chk=%llu gross=%llu mismatch_px=%llu demote=%llu retry=%llu) budget_ref=%llu dev_rebuild=%llu pfail=%llu busy=%llu gdi_px_saved=%llu idle_rel=%llu vram=%.1fMB present_us(last=%llu max=%llu) gates=0x%X model=%u pan(p=%llu hit=%llu reb=%llu zoom=%llu ovh=%llu mis=%llu clr=%llu)\n",
                g_cfg_ext.exp_gpu_timeline ? 1 : 0, static_cast<unsigned>(g_timeline_gpu.phase()),
                L(e.leases), L(e.presents), L(e.overlay_presents), L(e.skips_ruler), L(e.skips_clip), L(e.runs_ruler), L(e.runs_clip),
                L(e.harvests_ruler), L(e.harvests_body), L(e.harvest_drops), L(e.ruler_uploads), L(e.body_uploads),
                L(e.settles), L(e.handoff_finishes), L(e.handoff_resumes), L(e.watchdog_fires), L(e.teardowns),
                L(e.notify_scroll), L(e.notify_dirty), L(e.notify_queued), L(e.notify_offthread),
                static_cast<unsigned>(e.dirty_leased_or.load(std::memory_order_relaxed)),
                L(e.dirty_0e), L(e.dirty_other4),
                L(e.inv_dirty), L(e.inv_rkey), L(e.inv_bkey), L(e.inv_bcache),
                L(e.parity_checks), L(e.parity_gross), L(e.parity_mismatch_px), L(e.parity_demotions), L(e.parity_retries),
                L(e.budget_refusals), L(e.device_rebuilds), L(e.present_fails), L(e.present_busy_skips), L(e.gdi_px_saved), L(e.idle_releases),
                static_cast<double>(e.vram_bytes.load(std::memory_order_relaxed)) / (1024.0 * 1024.0),
                L(e.present_us_last), L(e.present_us_max),
                static_cast<unsigned>(e.last_gates.load(std::memory_order_relaxed)),
                static_cast<unsigned>(e.coord_model.load(std::memory_order_relaxed)),
                L(e.pan_presents), L(e.pan_ov_hits), L(e.pan_ov_rebuilds), L(e.zoom_rebuilds),
                L(e.ov_harvests), L(e.ov_mismatch), L(e.ov_slot_clears));
        }
        std::fprintf(f, "e66_icc_trc_cache: hits=%llu misses=%llu\n",
            static_cast<unsigned long long>(g_icc_trc_turbo.hits.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_icc_trc_turbo.misses.load(std::memory_order_relaxed)));
        std::fprintf(f, "swap_fast_zlib: calls=%llu raw_bytes=%llu comp_bytes=%llu\n",
            static_cast<unsigned long long>(g_swap_fast_zlib_calls.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_swap_fast_zlib_raw_bytes.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_swap_fast_zlib_comp_bytes.load(std::memory_order_relaxed)));
        std::fprintf(f, "mem_pressure: limit_mb=%.1f priv_mb=%.1f csp_slab_mb=%.1f eff_comp_mb=%.1f eff_slab_mb=%.1f pressure=%d pause(slab=%d comp=%d) drains=%llu trims=%llu\n",
            static_cast<double>(g_mem_pressure.last_mem_limit()) / (1024.0 * 1024.0),
            static_cast<double>(g_mem_pressure.last_priv_usage()) / (1024.0 * 1024.0),
            static_cast<double>(g_mem_pressure.last_csp_slab_bytes()) / (1024.0 * 1024.0),
            static_cast<double>(g_mem_pressure.last_eff_comp_bytes()) / (1024.0 * 1024.0),
            static_cast<double>(g_mem_pressure.last_eff_slab_bytes()) / (1024.0 * 1024.0),
            g_mem_pressure.under_pressure() ? 1 : 0,
            g_mem_pressure.pause_slab_pool() ? 1 : 0,
            g_mem_pressure.pause_comp_cache() ? 1 : 0,
            static_cast<unsigned long long>(g_mem_pressure.slab_drains()),
            static_cast<unsigned long long>(g_mem_pressure.comp_trims()));
        std::fprintf(f, "swap_io_coalesce: in(slabs=%llu orig_ios=%llu coal_ios=%llu) out(slabs=%llu orig_ios=%llu coal_ios=%llu) fb=%llu\n",
            static_cast<unsigned long long>(g_swap_io_coalesce.in_slabs()),
            static_cast<unsigned long long>(g_swap_io_coalesce.in_orig_ios()),
            static_cast<unsigned long long>(g_swap_io_coalesce.in_coalesced_ios()),
            static_cast<unsigned long long>(g_swap_io_coalesce.out_slabs()),
            static_cast<unsigned long long>(g_swap_io_coalesce.out_orig_ios()),
            static_cast<unsigned long long>(g_swap_io_coalesce.out_coalesced_ios()),
            static_cast<unsigned long long>(g_swap_io_coalesce.fallbacks()));
        std::fprintf(f, "e81_resample: e81(c=%llu px=%.1fM fb=%llu) e81b(c=%llu mt=%llu px=%.1fM fb=%llu m=0x%X) e81c(c=%llu d=%llu rh=%llu vh=%llu vu=%llu ev=%llu pool=%u/%u byp=%llu/%llu/%llu/%llu fb=%llu init=%d dev=\"%s\")\n",
            static_cast<unsigned long long>(g_bicubic_resample.calls.load(std::memory_order_relaxed)),
            static_cast<double>(g_bicubic_resample.pixels.load(std::memory_order_relaxed)) / 1e6,
            static_cast<unsigned long long>(g_bicubic_resample.fallbacks.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_resample_rect.calls.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_resample_rect.mt_dispatches.load(std::memory_order_relaxed)),
            static_cast<double>(g_resample_rect.pixels.load(std::memory_order_relaxed)) / 1e6,
            static_cast<unsigned long long>(g_resample_rect.fallbacks.load(std::memory_order_relaxed)),
            g_resample_rect.fb_mask.load(std::memory_order_relaxed),
            static_cast<unsigned long long>(g_gpu_bicubic.calls_handled.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_gpu_bicubic.gpu_dispatches.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_gpu_bicubic.ring_hits.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_gpu_bicubic.tile_vram_hits.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_gpu_bicubic.tile_vram_uploads.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_gpu_bicubic.tile_vram_evictions.load(std::memory_order_relaxed)),
            g_gpu_bicubic.active_pool_used.load(std::memory_order_relaxed),
            g_gpu_bicubic.active_pool_slots.load(std::memory_order_relaxed),
            static_cast<unsigned long long>(g_gpu_bicubic.bypass_interactive.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_gpu_bicubic.bypass_macro_tile.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_gpu_bicubic.bypass_thrash.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_gpu_bicubic.bypass_warming.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_gpu_bicubic.fallbacks.load(std::memory_order_relaxed)),
            g_gpu_bicubic.is_initialized() ? 1 : 0,
            g_gpu_bicubic.adapter_name()[0] ? g_gpu_bicubic.adapter_name() : "(uninit)");
        std::fprintf(f, "e82_gpu_playback: starts=%llu/%llu(byp=%llu) frames=%llu(scrub=%llu pan=%llu brush=%llu) fb=%llu nav_skip=%llu reuse=%llu(sub=%llu) tiles(disp=%llu skip=%llu up=%llu def=%llu) memo(pre=%llu fld=%llu) occ=%llu resamp=%llu ttff=%.2fms last(tot=%.2f sc=%.2f pl=%.2f up=%.2f dp=%.2f) vram=%.1fMB lod=%u ops=%u layers=%u/%u rej=0x%X ph=%u fail=%u\n",
            static_cast<unsigned long long>(g_gpu_playback.stats.play_starts_armed.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_gpu_playback.stats.play_starts_seen.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_gpu_playback.stats.play_starts_prerender_bypassed.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_gpu_playback.stats.frames_rendered.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_gpu_playback.stats.interactive_scrub_frames.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_gpu_playback.stats.interactive_pan_frames.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_gpu_playback.stats.interactive_brush_frames.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_gpu_playback.stats.frames_fallback.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_gpu_playback.stats.navigator_skips.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_gpu_playback.stats.same_frame_reuses.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_gpu_playback.stats.subset_reuses.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_gpu_playback.stats.tiles_dispatched.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_gpu_playback.stats.tiles_skipped.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_gpu_playback.stats.tiles_uploaded.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_gpu_playback.stats.tiles_deferred.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_gpu_playback.stats.prefix_memo_hits.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_gpu_playback.stats.folder_memo_hits.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_gpu_playback.stats.occluded_ops.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_gpu_playback.stats.resample_jobs.load(std::memory_order_relaxed)),
            static_cast<double>(g_gpu_playback.stats.last_ttff_us.load(std::memory_order_relaxed)) / 1000.0,
            static_cast<double>(g_gpu_playback.stats.last_total_us.load(std::memory_order_relaxed)) / 1000.0,
            static_cast<double>(g_gpu_playback.stats.last_scene_us.load(std::memory_order_relaxed)) / 1000.0,
            static_cast<double>(g_gpu_playback.stats.last_plan_us.load(std::memory_order_relaxed)) / 1000.0,
            static_cast<double>(g_gpu_playback.stats.last_upload_us.load(std::memory_order_relaxed)) / 1000.0,
            static_cast<double>(g_gpu_playback.stats.last_dispatch_us.load(std::memory_order_relaxed)) / 1000.0,
            static_cast<double>(g_gpu_playback.stats.vram_bytes.load(std::memory_order_relaxed)) / (1024.0 * 1024.0),
            g_gpu_playback.stats.last_lod.load(std::memory_order_relaxed),
            g_gpu_playback.stats.last_frame_ops.load(std::memory_order_relaxed),
            g_gpu_playback.stats.last_layers_visible.load(std::memory_order_relaxed),
            g_gpu_playback.stats.last_layers_total.load(std::memory_order_relaxed),
            g_gpu_playback.stats.last_reject_mask.load(std::memory_order_relaxed),
            g_gpu_playback.stats.last_phase.load(std::memory_order_relaxed),
            g_gpu_playback.stats.init_fail_step.load(std::memory_order_relaxed));
        std::fprintf(f, "e82_lower: rung_mask=0x%X mask_dup=%llu feature_mask=0x%08X ref_unknown_op=%llu play_rej=0x%X(br=%u feat=%u flg=0x%X cb50=0x%X d=%u fmt=0x%X cz=0x%X)\n",
            g_gpu_playback.stats.gp_rung_mask.load(std::memory_order_relaxed),
            static_cast<unsigned long long>(g_gpu_playback.stats.gp_mask_dup_total.load(std::memory_order_relaxed)),
            static_cast<unsigned>(g_cfg_ext.gpu_playback_feature_mask),
            static_cast<unsigned long long>(gp::g_ref_unknown_op_total.load(std::memory_order_relaxed)),
            g_gpu_playback.stats.last_play_reject_mask.load(std::memory_order_relaxed),
            g_gpu_playback.stats.last_play_reject_branch.load(std::memory_order_relaxed),
            g_gpu_playback.stats.last_play_reject_feature.load(std::memory_order_relaxed),
            g_gpu_playback.stats.last_play_reject_flags.load(std::memory_order_relaxed),
            g_gpu_playback.stats.last_play_reject_cb50_rva.load(std::memory_order_relaxed),
            g_gpu_playback.stats.last_play_reject_depth.load(std::memory_order_relaxed),
            g_gpu_playback.stats.last_play_reject_fmt.load(std::memory_order_relaxed),
            g_gpu_playback.stats.last_play_reject_cz.load(std::memory_order_relaxed));
        {
            const auto& gs = g_gpu_playback.stats;
            auto mb = [](uint64_t b) noexcept { return static_cast<double>(b) / (1024.0 * 1024.0); };
            std::fprintf(f, "e82_vram: gp_vram_ledger_bytes=%llu (%.1fMB) gp_vram_frame_bytes=%llu (%.1fMB) gp_vram_lut_bytes=%llu (%.1fMB) gp_vram_residue=%llu presenter=%llu (%.1fMB) arena_headroom=%.1fMB budget_refusals=%llu\n",
                static_cast<unsigned long long>(gs.gp_vram_ledger_bytes.load(std::memory_order_relaxed)), mb(gs.gp_vram_ledger_bytes.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(gs.gp_vram_frame_bytes.load(std::memory_order_relaxed)), mb(gs.gp_vram_frame_bytes.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(gs.gp_vram_lut_bytes.load(std::memory_order_relaxed)), mb(gs.gp_vram_lut_bytes.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(gs.gp_vram_residue.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(gs.gp_vram_presenter_bytes.load(std::memory_order_relaxed)), mb(gs.gp_vram_presenter_bytes.load(std::memory_order_relaxed)),
                mb(gs.gp_vram_arena_headroom.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(gs.gp_budget_refusals.load(std::memory_order_relaxed)));
            std::fprintf(f, "e82_lazy: mat_tiles=%llu mat_deferred=%llu mat_us_last=%llu mat_calls=%llu mat_refusals=%llu epoch_bumps=%llu lazy_frames=%llu clean_frames=%llu lazy_layers=%u sandbox_tripped=%u mask_renderer_ok=%u budget_ms=%u\n",
                static_cast<unsigned long long>(gs.gp_mat_tiles_total.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(gs.gp_mat_deferred_total.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(gs.gp_mat_us_last.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(gs.gp_mat_calls_total.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(gs.gp_mat_refusals_total.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(gs.gp_mat_epoch_bumps.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(gs.gp_lazy_frames.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(gs.gp_lazy_clean_frames.load(std::memory_order_relaxed)),
                gs.gp_lazy_layers_last.load(std::memory_order_relaxed),
                gs.gp_sandbox_tripped.load(std::memory_order_relaxed),
                gs.gp_mask_renderer_ok.load(std::memory_order_relaxed),
                static_cast<unsigned>(g_cfg_ext.gpu_playback_mat_budget_ms));
            std::fprintf(f, "e82_lut: frames=%llu layers_last=%u bakes=%llu rebakes=%llu rechecks=%llu uncertified=%llu last_reject=%u slots_live=%u uploads=%llu probe_us_last=%llu lut3d_bakes=%llu lut3d_uncert=%llu lut3d_layers_last=%u lut3d_slots_live=%u proof_active=%u proof_state=%u proof_bakes=%llu proof_uncert=%llu proof_rebakes=%llu proof_frames=%llu proof_max_err=%u proof_step_us_last=%llu\n",
                static_cast<unsigned long long>(gs.gp_lut_frames.load(std::memory_order_relaxed)),
                gs.gp_lut_layers_last.load(std::memory_order_relaxed),
                static_cast<unsigned long long>(gs.gp_lut_bakes_total.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(gs.gp_lut_rebakes_total.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(gs.gp_lut_rechecks_total.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(gs.gp_lut_uncertified_total.load(std::memory_order_relaxed)),
                gs.gp_lut_last_reject.load(std::memory_order_relaxed),
                gs.gp_lut_slots_live.load(std::memory_order_relaxed),
                static_cast<unsigned long long>(gs.gp_lut_uploads.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(gs.gp_lut_probe_us_last.load(std::memory_order_relaxed)),
                // Engine 82 PR 2B: tetrahedral 3D correction LUTs + Color Profile Proofing (vp_ps_).
                static_cast<unsigned long long>(gs.gp_lut3d_bakes_total.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(gs.gp_lut3d_uncert_total.load(std::memory_order_relaxed)),
                gs.gp_lut3d_layers_last.load(std::memory_order_relaxed),
                gs.gp_lut3d_slots_live.load(std::memory_order_relaxed),
                gs.gp_proof_active.load(std::memory_order_relaxed),
                gs.gp_proof_state.load(std::memory_order_relaxed),
                static_cast<unsigned long long>(gs.gp_proof_bakes_total.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(gs.gp_proof_uncert_total.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(gs.gp_proof_rebakes_total.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(gs.gp_proof_frames.load(std::memory_order_relaxed)),
                gs.gp_proof_max_err.load(std::memory_order_relaxed),
                static_cast<unsigned long long>(gs.gp_proof_probe_us_last.load(std::memory_order_relaxed)));
            std::fprintf(f, "e82_window: shifts=%llu reallocs=%llu refusals=%llu lod_capped=%u scrub_lod=%llu blank_white_frames=%llu hidpi_frames=%llu large_canvas_frames=%llu settle(ok=%llu to=%llu fb=%llu part=%llu)\n",
                static_cast<unsigned long long>(gs.gp_window_shifts.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(gs.gp_window_reallocs.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(gs.gp_window_refusals.load(std::memory_order_relaxed)),
                gs.gp_lod_capped.load(std::memory_order_relaxed),
                static_cast<unsigned long long>(gs.gp_scrub_preview_lod_frames.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(gs.gp_blank_white_frames.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(gs.gp_hidpi_frames.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(gs.gp_large_canvas_frames.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(gs.settle_detaches_clean.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(gs.settle_detaches_timeout.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(gs.settle_detaches_fallback.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(gs.settle_partial_skips.load(std::memory_order_relaxed)));
        }
        {
            const uint64_t pr_frames = g_prerender_frames.load(std::memory_order_relaxed);
            const uint64_t pr_hits   = g_prerender_tile_hits.load(std::memory_order_relaxed);
            const uint64_t pr_misses = g_prerender_tile_misses.load(std::memory_order_relaxed);
            const uint64_t pr_tot    = pr_hits + pr_misses;
            const double   pr_pct    = (pr_tot > 0ULL) ? (100.0 * static_cast<double>(pr_hits) / static_cast<double>(pr_tot)) : 0.0;
            std::fprintf(f, "prerender_cache: frames=%llu tile_hits=%llu tile_misses=%llu hit_rate=%.1f%% held=%llu epochs(sc=%llu e3=%llu nr=%llu ur=%llu) undo(raster=%llu batch_raster=%llu full=%llu)\n",
                static_cast<unsigned long long>(pr_frames),
                static_cast<unsigned long long>(pr_hits),
                static_cast<unsigned long long>(pr_misses),
                pr_pct,
                static_cast<unsigned long long>(g_stats.comp_cache_held_hits.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(timeline_3d_state().scene_edit_epoch.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(timeline_3d_state().edit_epoch_3d.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(timeline_3d_state().non_raster_edit_epoch.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(timeline_3d_state().undo_redo_epoch.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_undo_pure_raster_edits.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_undo_batch_raster_hits.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_undo_full_epoch_bumps.load(std::memory_order_relaxed)));
            std::fprintf(f, "play_start_latency: starts=%llu last(tot=%.2fms pre=%.2f loop=%.2f post=%.2f ctrl=%.2f emit=%.2f f=%llu clr=%d zc=%llu hit=%llu miss=%llu) tot(zc=%llu hit=%llu miss=%llu clears=%llu rva=0x%llX/0x%llX) play_stop(ui_pass=%llu mgr_stop=%llu cmd_res=%llu desync=%llu)\n",
                static_cast<unsigned long long>(g_play_start_stats.starts.load(std::memory_order_relaxed)),
                static_cast<double>(g_play_start_stats.last_total_us.load(std::memory_order_relaxed)) / 1000.0,
                static_cast<double>(g_play_start_stats.last_preloop_us.load(std::memory_order_relaxed)) / 1000.0,
                static_cast<double>(g_play_start_stats.last_loop_us.load(std::memory_order_relaxed)) / 1000.0,
                static_cast<double>(g_play_start_stats.last_postloop_us.load(std::memory_order_relaxed)) / 1000.0,
                static_cast<double>(g_play_start_stats.last_ctrl_start_us.load(std::memory_order_relaxed)) / 1000.0,
                static_cast<double>(g_play_start_stats.last_to_first_emit_us.load(std::memory_order_relaxed)) / 1000.0,
                static_cast<unsigned long long>(g_play_start_stats.last_frames.load(std::memory_order_relaxed)),
                g_play_start_stats.last_clear_flag.load(std::memory_order_relaxed),
                static_cast<unsigned long long>(g_play_start_stats.last_zc_skips.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_play_start_stats.last_load_hits.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_play_start_stats.last_load_misses.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_play_start_stats.total_zc_skips.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_play_start_stats.total_load_hits.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_play_start_stats.total_load_misses.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_play_start_stats.total_clear_calls.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_play_start_stats.last_clear_caller_rva.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_play_start_stats.last_clear_caller2_rva.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_playback_scrub.ui_clicks_passed_through()),
                static_cast<unsigned long long>(g_playback_scrub.mgr_synced_stops()),
                static_cast<unsigned long long>(g_playback_scrub.cmd_synced_resumes()),
                static_cast<unsigned long long>(g_playback_scrub.play_stop_desync_fixes()));
        }
        {
            const auto lp = g_layer_select_popup.stats();
            char last_lp[128]{};
            g_layer_select_popup.copy_last_layer_utf8(last_lp, sizeof(last_lp));
            std::fprintf(f, "layer_select_popup: shown=%llu sup_vis=%llu sup_unres=%llu sup_same=%llu sup_unfoc=%llu sup_dis=%llu fail(pid=%llu rd=%llu pr=%llu) thumbs=%llu icons=%llu res=%d panel_vis=%d pos=%u side=%u fade=%u last=\"%s\"\n",
                static_cast<unsigned long long>(lp.popups_shown),
                static_cast<unsigned long long>(lp.suppressed_panel_visible),
                static_cast<unsigned long long>(lp.suppressed_unresolved),
                static_cast<unsigned long long>(lp.suppressed_same_layer),
                static_cast<unsigned long long>(lp.suppressed_unfocused),
                static_cast<unsigned long long>(lp.suppressed_disabled),
                static_cast<unsigned long long>(lp.probe_id_failed),
                static_cast<unsigned long long>(lp.read_info_failed),
                static_cast<unsigned long long>(lp.present_failed),
                static_cast<unsigned long long>(lp.thumbs_rendered),
                static_cast<unsigned long long>(lp.icons_rendered),
                lp.last_resolved_palette ? 1 : 0,
                lp.last_panel_visible ? 1 : 0,
                g_cfg_ext.layer_select_popup_pos,
                g_cfg_ext.layer_select_popup_cursor_side,
                g_cfg_ext.layer_select_popup_fade_speed,
                last_lp);
        }
        {
            wchar_t cbg_w[128]{};
            g_cmdbar_groups.get_status_text(cbg_w, 128);
            char cbg_u8[256]{};
            WideCharToMultiByte(CP_UTF8, 0, cbg_w, -1, cbg_u8, sizeof(cbg_u8), nullptr, nullptr);
            std::fprintf(f, "command_bar_groups: enabled=%d pill_pos=%u status=\"%s\"\n",
                (g_cfg.enabled && g_cfg_ext.exp_command_bar_groups) ? 1 : 0,
                g_cfg_ext.cmdbar_group_pill_pos,
                cbg_u8);
        }
        {
            char hist_diag[512]{};
            g_file_history.format_diag_line(hist_diag, sizeof(hist_diag));
            std::fprintf(f, "running_file_history_diag: %s\n", hist_diag);
            std::fprintf(f, "clip_save_turbo: saves=%llu last_ms=%llu tot_ms=%llu guard(skip=%llu link=%llu copy=%llu) deflate(uni=%llu/%llu dir=%llu fb=%llu in_mb=%.1f out_mb=%.1f)\n",
                static_cast<unsigned long long>(ClipSaveTurboEngine::s_save_open_count.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(ClipSaveTurboEngine::s_save_last_ms.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(ClipSaveTurboEngine::s_save_total_ms.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(ClipSaveTurboEngine::s_guard_skipped.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(ClipSaveTurboEngine::s_guard_hardlinked.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(ClipSaveTurboEngine::s_fast_guard_copies.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(ClipSaveTurboEngine::s_uniform_hits.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(ClipSaveTurboEngine::s_uniform_misses.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(ClipSaveTurboEngine::s_direct_deflates.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(ClipSaveTurboEngine::s_fallbacks.load(std::memory_order_relaxed)),
                static_cast<double>(ClipSaveTurboEngine::s_bytes_in.load(std::memory_order_relaxed)) / (1024.0 * 1024.0),
                static_cast<double>(ClipSaveTurboEngine::s_bytes_out.load(std::memory_order_relaxed)) / (1024.0 * 1024.0));
        }
        {
            const auto slp = shift_line_pressure_engine().stats();
            std::fprintf(f, "shift_line_pressure: enhanced=%llu pts=%llu clamped=%llu mouse_fb=%llu lift_filt=%llu bypass=%llu rej=%llu def(up=%llu drg=%llu can=%llu smp=%llu drej=0x%X/%d:%d) range=%u..%u%% last=%.3f->%.3f snap(on=%d mod=%u step=%u.%u n=%llu prev=%llu/%llu mask_rw=%llu cls_miss=%llu last_kind=%d qu_rw=%llu/%llu) undo_rest=%llu(coord=%llu)\n",
                static_cast<unsigned long long>(slp.shift_lines_enhanced),
                static_cast<unsigned long long>(slp.points_modulated),
                static_cast<unsigned long long>(slp.bounds_clamped),
                static_cast<unsigned long long>(slp.mouse_fallbacks),
                static_cast<unsigned long long>(slp.lift_tail_filtered),
                static_cast<unsigned long long>(slp.bypass_disabled),
                static_cast<unsigned long long>(slp.finish_rejected),
                static_cast<unsigned long long>(slp.deferred_commits),
                static_cast<unsigned long long>(slp.deferred_drag_commits),
                static_cast<unsigned long long>(slp.deferred_cancels),
                static_cast<unsigned long long>(slp.deferred_peak_samples),
                slp.non_deferred_rej_mask,
                slp.last_rej_tool_mode,
                slp.last_rej_tool_flag,
                g_cfg_ext.shift_line_min_pressure_pct,
                g_cfg_ext.shift_line_max_pressure_pct,
                slp.last_p_start,
                slp.last_p_end,
                g_cfg_ext.shift_line_angle_snap ? 1 : 0,
                std::min<uint32_t>(g_cfg_ext.shift_line_snap_mod, 1u),
                ShiftLinePressureEngine::clamp_snap_deg_x10(g_cfg_ext.shift_line_snap_deg_x10) / 10u,
                ShiftLinePressureEngine::clamp_snap_deg_x10(g_cfg_ext.shift_line_snap_deg_x10) % 10u,
                static_cast<unsigned long long>(slp.angle_snaps),
                static_cast<unsigned long long>(slp.preview_snaps),
                static_cast<unsigned long long>(slp.preview_key_refreshes),
                static_cast<unsigned long long>(g_modkey_brush_snap_rewrites.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_tool_vdata_resolver.cls_misses()),
                g_tool_vdata_resolver.last_kind(),
                static_cast<unsigned long long>(g_modkey_fill_qu_rewrites.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_modkey_fill_sess_rewrites.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(slp.undo_restores),
                static_cast<unsigned long long>(slp.coord_fallbacks));
        }
        {
            const EmptyLayerEyeStats ele = g_empty_eye.stats();
            std::fprintf(f, "empty_layer_eye: on=%d hooked=%d draws=%llu items=%llu dimmed=%llu non_empty=%llu unmapped=%llu cache_hits=%llu tile_scans=%llu tile_memo=%llu deferred=%llu flips=%llu invalidates=%llu faults=%llu pass_us=%llu max_pass_us=%llu keys=%zu\n",
                empty_eye_live_on() ? 1 : 0,
                g_orig_layer_list_draw ? 1 : 0,
                static_cast<unsigned long long>(ele.draw_calls),
                static_cast<unsigned long long>(ele.items_seen),
                static_cast<unsigned long long>(ele.dimmed),
                static_cast<unsigned long long>(ele.non_empty),
                static_cast<unsigned long long>(ele.unmapped),
                static_cast<unsigned long long>(ele.cache_hits),
                static_cast<unsigned long long>(ele.tile_scans),
                static_cast<unsigned long long>(ele.tile_memo_hits),
                static_cast<unsigned long long>(ele.deferred),
                static_cast<unsigned long long>(ele.flips),
                static_cast<unsigned long long>(ele.invalidates),
                static_cast<unsigned long long>(ele.faults),
                static_cast<unsigned long long>(ele.last_pass_us),
                static_cast<unsigned long long>(ele.max_pass_us),
                g_empty_eye_view.key_count());
        }
        {
            const auto bsl = g_brush_size_lock.stats();
            std::fprintf(f, "brush_size_lock: locked=%u active=%d vis=%d paints=%llu toggles=%llu blk(sz=%llu drag=%llu sld=%llu)\n",
                bsl.locked_tools_count,
                bsl.active_tool_locked ? 1 : 0,
                bsl.icon_visible ? 1 : 0,
                static_cast<unsigned long long>(bsl.icon_paints),
                static_cast<unsigned long long>(bsl.toggles),
                static_cast<unsigned long long>(bsl.blocked_resizes),
                static_cast<unsigned long long>(bsl.blocked_drags),
                static_cast<unsigned long long>(bsl.blocked_slider_input));
        }
        {
            const auto vd = g_vertical_panel_dock.stats();
            std::fprintf(f, "vertical_panel_dock: ht=%llu lr=%llu created=%llu appended=%llu collapsed=%llu emptied=%llu active=%llu seh=%llu saves=%llu def=%llu rec=%llu heal=%llu hov=%llu drag=%llu/%llu/%llu ws_san=%llu/%llu ws_res=%llu ws_flat=%llu ws_drop=%llu\n",
                static_cast<unsigned long long>(vd.hittest_calls),
                static_cast<unsigned long long>(vd.hittest_lr_hits),
                static_cast<unsigned long long>(vd.splits_created),
                static_cast<unsigned long long>(vd.splits_appended),
                static_cast<unsigned long long>(vd.splits_collapsed),
                static_cast<unsigned long long>(vd.splits_emptied),
                static_cast<unsigned long long>(vd.active_split_rows),
                static_cast<unsigned long long>(vd.seh_guards_tripped),
                static_cast<unsigned long long>(vd.persistence_saves),
                static_cast<unsigned long long>(vd.deferred_reconciles),
                static_cast<unsigned long long>(vd.palettes_recovered),
                static_cast<unsigned long long>(vd.degenerate_heals),
                static_cast<unsigned long long>(vd.divider_hover_hits),
                static_cast<unsigned long long>(vd.divider_drags_started),
                static_cast<unsigned long long>(vd.divider_drags_completed),
                static_cast<unsigned long long>(vd.divider_drags_canceled),
                static_cast<unsigned long long>(vd.blobs_sanitized_load),
                static_cast<unsigned long long>(vd.blobs_sanitized_save),
                static_cast<unsigned long long>(vd.splits_restored),
                static_cast<unsigned long long>(vd.splits_flattened_off),
                static_cast<unsigned long long>(vd.splits_dropped_save));
        }
        const uint64_t b_cnt = g_canvas_blit_count.load(std::memory_order_relaxed);
        const uint64_t b_us  = g_canvas_blit_total_us.load(std::memory_order_relaxed);
        const uint64_t i_cnt = g_canvas_blit_active_intervals.load(std::memory_order_relaxed);
        const uint64_t i_us  = g_canvas_blit_interval_us_sum.load(std::memory_order_relaxed);
        const uint64_t n_cnt = g_canvas_blit_nonpb_intervals.load(std::memory_order_relaxed);
        const uint64_t n_us  = g_canvas_blit_nonpb_us_sum.load(std::memory_order_relaxed);
        const double avg_blit_ms = (b_cnt > 0) ? (static_cast<double>(b_us) / (static_cast<double>(b_cnt) * 1000.0)) : 0.0;
        const double avg_int_ms  = (i_cnt > 0) ? (static_cast<double>(i_us) / (static_cast<double>(i_cnt) * 1000.0)) : 0.0;
        const double est_fps     = (avg_int_ms > 0.05) ? (1000.0 / avg_int_ms) : 0.0;
        const double nonpb_ms    = (n_cnt > 0) ? (static_cast<double>(n_us) / (static_cast<double>(n_cnt) * 1000.0)) : 0.0;
        const double nonpb_fps   = (nonpb_ms > 0.05) ? (1000.0 / nonpb_ms) : 0.0;
        // Query canvas window monitor & refresh rate off the UI thread (for exact 165Hz vs 59Hz diagnosis!)
        char mon_tag[64] = "unknown";
        {
            HWND ch = reinterpret_cast<HWND>(g_canvas_last_blit_hwnd.load(std::memory_order_relaxed));
            if (!ch) ch = reinterpret_cast<HWND>(static_cast<uintptr_t>(g_stats.main_hwnd_seen.load(std::memory_order_relaxed)));
            if (ch && IsWindow(ch)) {
                HMONITOR hm = MonitorFromWindow(ch, MONITOR_DEFAULTTONEAREST);
                MONITORINFOEXW mi{};
                mi.cbSize = sizeof(mi);
                if (hm && GetMonitorInfoW(hm, &mi)) {
                    DEVMODEW dm{};
                    dm.dmSize = sizeof(dm);
                    uint32_t hz = 0u;
                    if (EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm)) {
                        hz = dm.dmDisplayFrequency;
                        if (hz >= 30u && hz <= 540u) {
                            g_pacer_cached_mon_hz.store(hz, std::memory_order_relaxed);
                        }
                    }
                    char dev_a[36]{};
                    for (int k = 0; k < 31 && mi.szDevice[k]; ++k) {
                        dev_a[k] = (mi.szDevice[k] >= 32 && mi.szDevice[k] < 127) ? static_cast<char>(mi.szDevice[k]) : '?';
                    }
                    std::snprintf(mon_tag, sizeof(mon_tag), "%s@%uHz", dev_a, hz);
                }
            }
        }
        const char* ext_lim = detect_external_frame_limiter_module();
        std::fprintf(f, "v376_canvas_pacing: phys_cores=%u workers=%u l3_mb=%.1f fg_1ms=%d dispatches=%llu warm=%llu cold=%llu inline_c2=%llu blits=%llu avg_blit_ms=%.2f all_fps=%.1f nonpb_int=%llu nonpb_ms=%.2f nonpb_fps=%.1f last_blit=%dx%d mon=%s ext_limiter=%s\n",
            detect_physical_core_count(),
            g_fast_canvas_pool.worker_count(),
            static_cast<double>(detect_l3_cache_bytes()) / (1024.0 * 1024.0),
            g_fg_1ms_timer_active.load(std::memory_order_relaxed) ? 1 : 0,
            static_cast<unsigned long long>(g_fast_canvas_pool.dispatches()),
            static_cast<unsigned long long>(g_fast_canvas_pool.warm_wakes()),
            static_cast<unsigned long long>(g_fast_canvas_pool.cold_wakes()),
            static_cast<unsigned long long>(g_fast_canvas_pool.inline_c2()),
            static_cast<unsigned long long>(b_cnt),
            avg_blit_ms,
            est_fps,
            static_cast<unsigned long long>(n_cnt),
            nonpb_ms,
            nonpb_fps,
            g_canvas_last_blit_w.load(std::memory_order_relaxed),
            g_canvas_last_blit_h.load(std::memory_order_relaxed),
            mon_tag,
            ext_lim ? ext_lim : "none");
        {
            const uint64_t t_blits = g_ab_blit_count[1].load(std::memory_order_relaxed);
            const uint64_t t_bus   = g_ab_blit_total_us[1].load(std::memory_order_relaxed);
            const uint64_t t_nint  = g_ab_nonpb_intervals[1].load(std::memory_order_relaxed);
            const uint64_t t_nus   = g_ab_nonpb_us_sum[1].load(std::memory_order_relaxed);
            const uint64_t s_blits = g_ab_blit_count[0].load(std::memory_order_relaxed);
            const uint64_t s_bus   = g_ab_blit_total_us[0].load(std::memory_order_relaxed);
            const uint64_t s_nint  = g_ab_nonpb_intervals[0].load(std::memory_order_relaxed);
            const uint64_t s_nus   = g_ab_nonpb_us_sum[0].load(std::memory_order_relaxed);
            const double t_bms = t_blits ? (static_cast<double>(t_bus) / (static_cast<double>(t_blits) * 1000.0)) : 0.0;
            const double t_nms = t_nint  ? (static_cast<double>(t_nus) / (static_cast<double>(t_nint)  * 1000.0)) : 0.0;
            const double t_fps = (t_nms > 0.05) ? (1000.0 / t_nms) : 0.0;
            const double s_bms = s_blits ? (static_cast<double>(s_bus) / (static_cast<double>(s_blits) * 1000.0)) : 0.0;
            const double s_nms = s_nint  ? (static_cast<double>(s_nus) / (static_cast<double>(s_nint)  * 1000.0)) : 0.0;
            const double s_fps = (s_nms > 0.05) ? (1000.0 / s_nms) : 0.0;
            std::fprintf(f, "v3733_ab_pacing: turbo_on(blits=%llu avg_blit_ms=%.2f nonpb_int=%llu nonpb_ms=%.2f nonpb_fps=%.1f) | stock_off(blits=%llu avg_blit_ms=%.2f nonpb_int=%llu nonpb_ms=%.2f nonpb_fps=%.1f)\n",
                static_cast<unsigned long long>(t_blits), t_bms,
                static_cast<unsigned long long>(t_nint), t_nms, t_fps,
                static_cast<unsigned long long>(s_blits), s_bms,
                static_cast<unsigned long long>(s_nint), s_nms, s_fps);
            static const char* const kBktNames[3] = { "small(<262k)", "med(262k-1.5M)", "full(>=1.5M)" };
            for (int bi = 0; bi < 3; ++bi) {
                const uint64_t on_n  = g_ab_bkt_cnt[1][bi].load(std::memory_order_relaxed);
                const uint64_t on_r  = g_ab_bkt_rend_us[1][bi].load(std::memory_order_relaxed);
                const uint64_t on_b  = g_ab_bkt_blit_us[1][bi].load(std::memory_order_relaxed);
                const uint64_t off_n = g_ab_bkt_cnt[0][bi].load(std::memory_order_relaxed);
                const uint64_t off_r = g_ab_bkt_rend_us[0][bi].load(std::memory_order_relaxed);
                const uint64_t off_b = g_ab_bkt_blit_us[0][bi].load(std::memory_order_relaxed);
                if (on_n > 0 || off_n > 0) {
                    const double on_rms  = on_n  ? (static_cast<double>(on_r)  / (static_cast<double>(on_n)  * 1000.0)) : 0.0;
                    const double on_bms  = on_n  ? (static_cast<double>(on_b)  / (static_cast<double>(on_n)  * 1000.0)) : 0.0;
                    const double off_rms = off_n ? (static_cast<double>(off_r) / (static_cast<double>(off_n) * 1000.0)) : 0.0;
                    const double off_bms = off_n ? (static_cast<double>(off_b) / (static_cast<double>(off_n) * 1000.0)) : 0.0;
                    std::fprintf(f, "v386_ab_%s: on(n=%llu rend=%.2fms blit=%.2fms) | off(n=%llu rend=%.2fms blit=%.2fms)\n",
                        kBktNames[bi],
                        static_cast<unsigned long long>(on_n), on_rms, on_bms,
                        static_cast<unsigned long long>(off_n), off_rms, off_bms);
                }
            }
        }
        const uint64_t cel_h = g_cel_label_cache.hits();
        const uint64_t cel_m = g_cel_label_cache.misses();
        const double cel_rate = (cel_h + cel_m > 0) ? (100.0 * static_cast<double>(cel_h) / static_cast<double>(cel_h + cel_m)) : 0.0;
        std::fprintf(f, "e67_cel_label_cache: hits=%llu misses=%llu bypasses=%llu entries=%zu hit_rate=%.1f%%\n",
            static_cast<unsigned long long>(cel_h),
            static_cast<unsigned long long>(cel_m),
            static_cast<unsigned long long>(g_cel_label_cache.bypasses()),
            g_cel_label_cache.entries(),
            cel_rate);
        std::fprintf(f, "e68_viewport_bilinear_scanline: calls=%llu pixels=%llu edge_px=%llu oob_tiles=%llu fallbacks=%llu rej_mask=0x%X last_flt=%d\n",
            static_cast<unsigned long long>(g_vp_bilinear_scanline.calls()),
            static_cast<unsigned long long>(g_vp_bilinear_scanline.pixels()),
            static_cast<unsigned long long>(g_vp_bilinear_scanline.edge_pixels()),
            static_cast<unsigned long long>(g_vp_bilinear_scanline.oob_tiles()),
            static_cast<unsigned long long>(g_vp_bilinear_scanline.fallbacks()),
            g_vp_bilinear_scanline.reject_mask(),
            g_vp_bilinear_scanline.last_reject_filter());
        {
            auto calc_pct = [](const std::atomic<uint32_t>* ring, double& out_p50_ms, double& out_p90_ms) -> uint32_t {
                uint32_t s[kNonPbRingSize]{};
                uint32_t n = 0;
                for (uint32_t i = 0; i < kNonPbRingSize; ++i) {
                    const uint32_t v = ring[i].load(std::memory_order_relaxed);
                    if (v > 0u) s[n++] = v;
                }
                if (n > 0u) {
                    std::sort(s, s + n);
                    out_p50_ms = static_cast<double>(s[n / 2u]) / 1000.0;
                    out_p90_ms = static_cast<double>(s[(n * 9u) / 10u]) / 1000.0;
                } else {
                    out_p50_ms = out_p90_ms = 0.0;
                }
                return n;
            };
            double p50_ms = 0.0, p90_ms = 0.0;
            const uint32_t nsamp = calc_pct(g_nonpb_gap_ring, p50_ms, p90_ms);
            double ap50_ms = 0.0, ap90_ms = 0.0;
            const uint32_t ansamp = calc_pct(g_any_gap_ring, ap50_ms, ap90_ms);
            double fp50_ms = 0.0, fp90_ms = 0.0;
            const uint32_t fnsamp = calc_pct(g_full_gap_ring, fp50_ms, fp90_ms);
            const double p50_fps  = (p50_ms  > 0.05) ? (1000.0 / p50_ms)  : 0.0;
            const double p90_fps  = (p90_ms  > 0.05) ? (1000.0 / p90_ms)  : 0.0;
            const double ap50_fps = (ap50_ms > 0.05) ? (1000.0 / ap50_ms) : 0.0;
            const double ap90_fps = (ap90_ms > 0.05) ? (1000.0 / ap90_ms) : 0.0;
            const double fp50_fps = (fp50_ms > 0.05) ? (1000.0 / fp50_ms) : 0.0;
            const double fp90_fps = (fp90_ms > 0.05) ? (1000.0 / fp90_ms) : 0.0;
            const uint64_t fb_n  = g_full_blit_count.load(std::memory_order_relaxed);
            const uint64_t fb_us = g_full_blit_us_sum.load(std::memory_order_relaxed);
            const uint64_t mb_n  = g_med_blit_count.load(std::memory_order_relaxed);
            const uint64_t mb_us = g_med_blit_us_sum.load(std::memory_order_relaxed);
            const double fb_ms   = fb_n ? (static_cast<double>(fb_us) / (static_cast<double>(fb_n) * 1000.0)) : 0.0;
            const double mb_ms   = mb_n ? (static_cast<double>(mb_us) / (static_cast<double>(mb_n) * 1000.0)) : 0.0;
            const uint64_t ac_n  = g_any_canvas_nonpb_intervals.load(std::memory_order_relaxed);
            const uint64_t ac_us = g_any_canvas_nonpb_us_sum.load(std::memory_order_relaxed);
            const double ac_ms   = ac_n ? (static_cast<double>(ac_us) / (static_cast<double>(ac_n) * 1000.0)) : 0.0;
            const double ac_fps  = (ac_ms > 0.05) ? (1000.0 / ac_ms) : 0.0;
            std::fprintf(f, "v3734_fps_dist: large(n=%u p50=%.2fms/%.1ffps p90=%.2fms/%.1ffps b_lt9=%llu b_9_17=%llu b_17_35=%llu b_35_150=%llu) | any(n=%u p50=%.2fms/%.1ffps p90=%.2fms/%.1ffps avg=%.2fms/%.1ffps) | full_vp(n=%u p50=%.2fms/%.1ffps p90=%.2fms/%.1ffps) | full_blit(n=%llu ms=%.2f) med_blit(n=%llu ms=%.2f)\n",
                nsamp, p50_ms, p50_fps, p90_ms, p90_fps,
                static_cast<unsigned long long>(g_nonpb_bucket_lt9.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_nonpb_bucket_9_17.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_nonpb_bucket_17_35.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_nonpb_bucket_35_150.load(std::memory_order_relaxed)),
                ansamp, ap50_ms, ap50_fps, ap90_ms, ap90_fps, ac_ms, ac_fps,
                fnsamp, fp50_ms, fp50_fps, fp90_ms, fp90_fps,
                static_cast<unsigned long long>(fb_n), fb_ms,
                static_cast<unsigned long long>(mb_n), mb_ms);
            const uint64_t sn = g_stage_samples.load(std::memory_order_relaxed);
            const uint64_t fn = g_full_stage_samples.load(std::memory_order_relaxed);
            const double s_idle = sn ? (static_cast<double>(g_stage_idle_us_sum.load(std::memory_order_relaxed)) / (static_cast<double>(sn) * 1000.0)) : 0.0;
            const double s_wait = sn ? (static_cast<double>(g_stage_wait_us_sum.load(std::memory_order_relaxed)) / (static_cast<double>(sn) * 1000.0)) : 0.0;
            const double s_rend = sn ? (static_cast<double>(g_stage_render_us_sum.load(std::memory_order_relaxed)) / (static_cast<double>(sn) * 1000.0)) : 0.0;
            const double s_blit = sn ? (static_cast<double>(g_stage_blit_us_sum.load(std::memory_order_relaxed)) / (static_cast<double>(sn) * 1000.0)) : 0.0;
            const double f_idle = fn ? (static_cast<double>(g_full_stage_idle_us_sum.load(std::memory_order_relaxed)) / (static_cast<double>(fn) * 1000.0)) : 0.0;
            const double f_wait = fn ? (static_cast<double>(g_full_stage_wait_us_sum.load(std::memory_order_relaxed)) / (static_cast<double>(fn) * 1000.0)) : 0.0;
            const double f_rend = fn ? (static_cast<double>(g_full_stage_render_us_sum.load(std::memory_order_relaxed)) / (static_cast<double>(fn) * 1000.0)) : 0.0;
            const double f_blit = fn ? (static_cast<double>(g_full_stage_blit_us_sum.load(std::memory_order_relaxed)) / (static_cast<double>(fn) * 1000.0)) : 0.0;
            std::fprintf(f, "v3735_4stage_ms: all(n=%llu idle=%.2f wait=%.2f render=%.2f blit=%.2f) | full_vp(n=%llu idle=%.2f wait=%.2f render=%.2f blit=%.2f)\n",
                static_cast<unsigned long long>(sn), s_idle, s_wait, s_rend, s_blit,
                static_cast<unsigned long long>(fn), f_idle, f_wait, f_rend, f_blit);
        }
        {
            const uint32_t mon_hz = g_pacer_cached_mon_hz.load(std::memory_order_relaxed);
            const uint32_t eff_hz = (mon_hz >= 120u) ? mon_hz : 120u;
            const uint64_t period_us = 1000000ULL / static_cast<uint64_t>(eff_hz);
            const uint64_t target_us = (period_us > 2400ULL) ? (period_us - 1200ULL) : (period_us / 2ULL);
            const uint64_t fl_n  = g_e69_flushes.load(std::memory_order_relaxed);
            const uint64_t fl_us = g_e69_flush_us_sum.load(std::memory_order_relaxed);
            const double fl_ms   = fl_n ? (static_cast<double>(fl_us) / (static_cast<double>(fl_n) * 1000.0)) : 0.0;
            std::fprintf(f, "e69_120fps_pacer: target_us=%llu mon_hz=%u dirty_marks=%llu flushes=%llu avg_flush_ms=%.2f skip_clean=%llu msgs(mouse=%llu m800c=%llu wt=%llu ptr=%llu tmr=%llu oth=%llu last_oth=0x%X) | nonpb_pwtimers(le10=%llu 11_20=%llu 21_40=%llu gt40=%llu)\n",
                static_cast<unsigned long long>(target_us), mon_hz,
                static_cast<unsigned long long>(g_e69_dirty_marks.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(fl_n), fl_ms,
                static_cast<unsigned long long>(g_e69_skipped_not_dirty.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_e69_msg_mouse.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_e69_msg_800c.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_e69_msg_wintab.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_e69_msg_ptr.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_e69_msg_timer.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_e69_msg_other.load(std::memory_order_relaxed)),
                g_e69_last_other_msg.load(std::memory_order_relaxed),
                static_cast<unsigned long long>(g_nonpb_pwtimer_le10.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_nonpb_pwtimer_11_20.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_nonpb_pwtimer_21_40.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_nonpb_pwtimer_gt40.load(std::memory_order_relaxed)));
        }
        std::fprintf(f, "e70_viewport_areabox_scanline: calls=%llu pixels=%llu edge_px=%llu oob_tiles=%llu fallbacks=%llu rej_mask=0x%X last_flt=%d | e26_nearest_live=%llu\n",
            static_cast<unsigned long long>(g_vp_areabox_scanline.calls()),
            static_cast<unsigned long long>(g_vp_areabox_scanline.pixels()),
            static_cast<unsigned long long>(g_vp_areabox_scanline.edge_pixels()),
            static_cast<unsigned long long>(g_vp_areabox_scanline.oob_tiles()),
            static_cast<unsigned long long>(g_vp_areabox_scanline.fallbacks()),
            g_vp_areabox_scanline.reject_mask(),
            g_vp_areabox_scanline.last_reject_filter(),
            static_cast<unsigned long long>(g_vp_nearest_live_calls.load(std::memory_order_relaxed)));
        std::fprintf(f, "e70b_viewport_areabox_downscale: calls=%llu pixels=%llu edge_px=%llu oob_tiles=%llu fallbacks=%llu rej_mask=0x%X flt=%d..%d last_rej_flt=%d\n",
            static_cast<unsigned long long>(g_vp_areabox_downscale.calls()),
            static_cast<unsigned long long>(g_vp_areabox_downscale.pixels()),
            static_cast<unsigned long long>(g_vp_areabox_downscale.edge_pixels()),
            static_cast<unsigned long long>(g_vp_areabox_downscale.oob_tiles()),
            static_cast<unsigned long long>(g_vp_areabox_downscale.fallbacks()),
            g_vp_areabox_downscale.reject_mask(),
            g_vp_areabox_downscale.min_filter_seen(),
            g_vp_areabox_downscale.max_filter_seen(),
            g_vp_areabox_downscale.last_reject_filter());
        {
            const uint64_t h71 = g_e71_hits.load(std::memory_order_relaxed);
            const double p71 = h71 ? (static_cast<double>(g_e71_prep_us.load(std::memory_order_relaxed))   / (static_cast<double>(h71) * 1000.0)) : 0.0;
            const double c71 = h71 ? (static_cast<double>(g_e71_copy_us.load(std::memory_order_relaxed))   / (static_cast<double>(h71) * 1000.0)) : 0.0;
            const double b71 = h71 ? (static_cast<double>(g_e71_bitblt_us.load(std::memory_order_relaxed)) / (static_cast<double>(h71) * 1000.0)) : 0.0;
            std::fprintf(f, "e71_viewport_fast_blit: hits=%llu prep=%.2fms copy=%.2fms bitblt=%.2fms total=%.2fms | skip_scale=%llu last_scale=%.3f aborts=%llu\n",
                static_cast<unsigned long long>(h71), p71, c71, b71, p71 + c71 + b71,
                static_cast<unsigned long long>(g_e71_skip_scale.load(std::memory_order_relaxed)),
                static_cast<double>(g_e71_last_scale_milli.load(std::memory_order_relaxed)) / 1000.0,
                static_cast<unsigned long long>(g_e71_aborts.load(std::memory_order_relaxed)));
            for (int bi = 0; bi < 2; ++bi) {
                const auto& b = g_rb_stats[bi];
                const uint64_t n = b.frames.load(std::memory_order_relaxed);
                auto ms_of = [&](const std::atomic<uint64_t>& a) -> double {
                    return n ? (static_cast<double>(a.load(std::memory_order_relaxed)) / (static_cast<double>(n) * 1000.0)) : 0.0;
                };
                const double tot   = ms_of(b.total_us);
                const double p_cmp = ms_of(b.pfor_comp_us);
                const double p_nr  = ms_of(b.pfor_near_us);
                const double p_bil = ms_of(b.pfor_bil_us);
                const double p_box = ms_of(b.pfor_box_us);
                const double p_mix = ms_of(b.pfor_mix_us);
                const double p_oth = ms_of(b.pfor_oth_us);
                const double t_cmp = ms_of(b.top_comp_us);
                const double t_vp  = ms_of(b.top_vp_us);
                const double clr   = ms_of(b.clear_us);
                const double cmpr  = ms_of(b.comprect_us);
                const double fl    = ms_of(b.fill_us);
                const double cp    = ms_of(b.copy_us);
                const double ov    = ms_of(b.overlay_us);
                const double bil_o = ms_of(b.bil_off_us);
                const double ar_o  = ms_of(b.area_off_us);
                const double gtxt  = ms_of(b.gdi_txt_us);
                const double blkt  = ms_of(b.blk_top_us);
                const double slbl  = ms_of(b.slab_lk_us);
                const double uxdr  = ms_of(b.ux_draw_us);
                const double dync  = ms_of(b.dyncast_us);
                const double invp  = ms_of(b.inv_pt_us);
                const double rcpu  = ms_of(b.render_cpu_us);
                const double sum_s = p_cmp + p_nr + p_bil + p_box + p_mix + p_oth + t_cmp + t_vp + clr + cmpr + fl + cp + ov + bil_o + ar_o + gtxt + blkt + slbl + uxdr + dync + invp;
                const double resid = (tot > sum_s) ? (tot - sum_s) : 0.0;
                const double pfor_c = n ? (static_cast<double>(b.pfor_calls.load(std::memory_order_relaxed)) / static_cast<double>(n)) : 0.0;
                const double ov_c   = n ? (static_cast<double>(b.overlay_calls.load(std::memory_order_relaxed)) / static_cast<double>(n)) : 0.0;
                const double bil_c  = n ? (static_cast<double>(b.bil_off_calls.load(std::memory_order_relaxed)) / static_cast<double>(n)) : 0.0;
                const double ar_c   = n ? (static_cast<double>(b.area_off_calls.load(std::memory_order_relaxed)) / static_cast<double>(n)) : 0.0;
                const double ch_f   = n ? (static_cast<double>(b.comp_hits.load(std::memory_order_relaxed)) / static_cast<double>(n)) : 0.0;
                const double cm_f   = n ? (static_cast<double>(b.comp_misses.load(std::memory_order_relaxed)) / static_cast<double>(n)) : 0.0;
                std::fprintf(f, "v3736_render_ms_%s(n=%llu tot=%.2f cpu=%.2f): pfor(c=%.1f cmp=%.2f near=%.2f bil=%.2f box=%.2f mix=%.2f oth=%.2f/0x%llX) top(cmp=%.2f vp=%.2f) mt(clr=%.2f cmpr=%.2f fill=%.2f copy=%.2f) resamp(bil=%.1f/%.2f area=%.1f/%.2f) ov(c=%.1f %.2f) resid=%.2f | cache/f(h=%.1f m=%.1f)\n",
                    bi == 0 ? "all" : "full",
                    static_cast<unsigned long long>(n), tot, rcpu,
                    pfor_c, p_cmp, p_nr, p_bil, p_box, p_mix, p_oth,
                    static_cast<unsigned long long>(g_pfor_oth_last_rva.load(std::memory_order_relaxed)),
                    t_cmp, t_vp, clr, cmpr, fl, cp, bil_c, bil_o, ar_c, ar_o, ov_c, ov, resid, ch_f, cm_f);
                if (bi == 1) {
                    const double gt_c = n ? (static_cast<double>(b.gdi_txt_calls.load(std::memory_order_relaxed)) / static_cast<double>(n)) : 0.0;
                    const double bt_c = n ? (static_cast<double>(b.blk_top_calls.load(std::memory_order_relaxed)) / static_cast<double>(n)) : 0.0;
                    const double sl_c = n ? (static_cast<double>(b.slab_lk_calls.load(std::memory_order_relaxed)) / static_cast<double>(n)) : 0.0;
                    const double ux_c = n ? (static_cast<double>(b.ux_draw_calls.load(std::memory_order_relaxed)) / static_cast<double>(n)) : 0.0;
                    const double dy_c = n ? (static_cast<double>(b.dyncast_calls.load(std::memory_order_relaxed)) / static_cast<double>(n)) : 0.0;
                    const double iv_c = n ? (static_cast<double>(b.inv_pt_calls.load(std::memory_order_relaxed)) / static_cast<double>(n)) : 0.0;
                    std::fprintf(f, "v3741_resid_full: gdi_txt=%.1f/%.2fms blk_top=%.1f/%.2fms slab_lk=%.1f/%.2fms ux_draw=%.1f/%.2fms dyncast=%.1f/%.2fms inv_pt=%.1f/%.2fms rem_resid=%.2fms\n",
                        gt_c, gtxt, bt_c, blkt, sl_c, slbl, ux_c, uxdr, dy_c, dync, iv_c, invp, resid);
                }
            }
            // v3.7.37: Unique content FPS, input arrival FPS, idle wait_in vs proc_in split, and DWM/monitor audit
            auto calc_pct128 = [](const std::atomic<uint32_t>* ring, double& out_p50_ms, double& out_p90_ms) -> uint32_t {
                uint32_t s[128]{};
                uint32_t n = 0;
                for (uint32_t i = 0; i < 128u; ++i) {
                    const uint32_t v = ring[i].load(std::memory_order_relaxed);
                    if (v > 0u) s[n++] = v;
                }
                if (n > 0u) {
                    std::sort(s, s + n);
                    out_p50_ms = static_cast<double>(s[n / 2u]) / 1000.0;
                    out_p90_ms = static_cast<double>(s[(n * 9u) / 10u]) / 1000.0;
                } else {
                    out_p50_ms = out_p90_ms = 0.0;
                }
                return n;
            };
            double uf50 = 0.0, uf90 = 0.0, mb50 = 0.0, mb90 = 0.0;
            const uint32_t ufn = calc_pct128(g_unique_full_ring, uf50, uf90);
            const uint32_t mbn = calc_pct128(g_med_gap_ring, mb50, mb90);
            const uint64_t ucnt = g_e71_unique_frames.load(std::memory_order_relaxed);
            const uint64_t dcnt = g_e71_dup_frames.load(std::memory_order_relaxed);
            const double dup_pct = (ucnt + dcnt > 0) ? (100.0 * static_cast<double>(dcnt) / static_cast<double>(ucnt + dcnt)) : 0.0;
            std::fprintf(f, "v3737_unique_fps: unique_full(n=%u p50=%.2fms/%.1ffps p90=%.2fms/%.1ffps uniq=%llu dup=%llu dup_pct=%.1f%%) | med_brush(n=%u p50=%.2fms/%.1ffps p90=%.2fms/%.1ffps)\n",
                ufn, uf50, (uf50 > 0.05 ? 1000.0 / uf50 : 0.0), uf90, (uf90 > 0.05 ? 1000.0 / uf90 : 0.0),
                static_cast<unsigned long long>(ucnt), static_cast<unsigned long long>(dcnt), dup_pct,
                mbn, mb50, (mb50 > 0.05 ? 1000.0 / mb50 : 0.0), mb90, (mb90 > 0.05 ? 1000.0 / mb90 : 0.0));

            double md50 = 0, md90 = 0, wt50 = 0, wt90 = 0, pt50 = 0, pt90 = 0, m250 = 0, m290 = 0;
            const uint32_t mdn = calc_pct128(g_in_mouse_drag.ring, md50, md90);
            const uint32_t wtn = calc_pct128(g_in_wintab.ring, wt50, wt90);
            const uint32_t ptn = calc_pct128(g_in_ptr.ring, pt50, pt90);
            const uint32_t m2n = calc_pct128(g_in_8002.ring, m250, m290);
            std::fprintf(f, "v3737_input_fps: mouse_drag(c=%llu n=%u p50=%.2fms/%.0fHz p90=%.2fms) | wintab(c=%llu n=%u p50=%.2fms/%.0fHz p90=%.2fms) | ptr(c=%llu n=%u p50=%.2fms/%.0fHz) | m8002(c=%llu n=%u p50=%.2fms/%.0fHz p90=%.2fms)\n",
                static_cast<unsigned long long>(g_in_mouse_drag.count.load(std::memory_order_relaxed)), mdn, md50, (md50 > 0.05 ? 1000.0 / md50 : 0.0), md90,
                static_cast<unsigned long long>(g_in_wintab.count.load(std::memory_order_relaxed)), wtn, wt50, (wt50 > 0.05 ? 1000.0 / wt50 : 0.0), wt90,
                static_cast<unsigned long long>(g_in_ptr.count.load(std::memory_order_relaxed)), ptn, pt50, (pt50 > 0.05 ? 1000.0 / pt50 : 0.0),
                static_cast<unsigned long long>(g_in_8002.count.load(std::memory_order_relaxed)), m2n, m250, (m250 > 0.05 ? 1000.0 / m250 : 0.0), m290);

            auto print_split = [&](const char* tag, const SplitStageBucket& sb) {
                const uint64_t sn = sb.n.load(std::memory_order_relaxed);
                auto sm = [&](const std::atomic<uint64_t>& a) -> double {
                    return sn ? (static_cast<double>(a.load(std::memory_order_relaxed)) / (static_cast<double>(sn) * 1000.0)) : 0.0;
                };
                const double im = sn ? (static_cast<double>(sb.in_msgs.load(std::memory_order_relaxed)) / static_cast<double>(sn)) : 0.0;
                std::fprintf(f, "v3737_idle_%s(n=%llu): wait_in=%.2f proc_in=%.2f(cpu=%.2f) wait_paint=%.2f render=%.2f blit=%.2f in_msgs/f=%.1f\n",
                    tag, static_cast<unsigned long long>(sn),
                    sm(sb.wait_in_us), sm(sb.proc_in_us), sm(sb.proc_in_cpu_us), sm(sb.wait_paint_us), sm(sb.render_us), sm(sb.blit_us), im);
            };
            print_split("full", g_split_full);
            print_split("med",  g_split_med);
            std::fprintf(f, "v3737_dirty_trig: mouse=%llu wt=%llu ptr=%llu m8002=%llu tmr=%llu oth=%llu last_oth=0x%X\n",
                static_cast<unsigned long long>(g_trig_mouse.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_trig_wt.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_trig_ptr.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_trig_8002.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_trig_tmr.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_trig_oth.load(std::memory_order_relaxed)),
                g_trig_last_oth.load(std::memory_order_relaxed));

            // Off-UI-thread audit of CSP canvas HWND styles, DWM timing, and per-monitor CSP window placement
            struct MonAuditCtx { DWORD pid; int total; int hi_hz; int lo_hz; uint32_t min_hz; };
            MonAuditCtx ma{ GetCurrentProcessId(), 0, 0, 0, 999u };
            EnumWindows([](HWND hw, LPARAM lp) -> BOOL {
                auto* c = reinterpret_cast<MonAuditCtx*>(lp);
                DWORD wp = 0;
                GetWindowThreadProcessId(hw, &wp);
                if (wp != c->pid || !IsWindowVisible(hw)) return TRUE;
                RECT rc{};
                if (!GetWindowRect(hw, &rc) || (rc.right - rc.left) < 16 || (rc.bottom - rc.top) < 16) return TRUE;
                ++c->total;
                HMONITOR hm = MonitorFromWindow(hw, MONITOR_DEFAULTTONEAREST);
                MONITORINFOEXW mi{}; mi.cbSize = sizeof(mi);
                if (hm && GetMonitorInfoW(hm, &mi)) {
                    DEVMODEW dm{}; dm.dmSize = sizeof(dm);
                    if (EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm) && dm.dmDisplayFrequency > 0) {
                        if (dm.dmDisplayFrequency >= 120u) ++c->hi_hz;
                        else ++c->lo_hz;
                        if (dm.dmDisplayFrequency < c->min_hz) c->min_hz = dm.dmDisplayFrequency;
                    }
                }
                return TRUE;
            }, reinterpret_cast<LPARAM>(&ma));
            HWND ch = reinterpret_cast<HWND>(g_canvas_last_blit_hwnd.load(std::memory_order_relaxed));
            RECT crc{};
            if (ch && IsWindow(ch)) GetClientRect(ch, &crc);
            const ULONG_PTR st_w = (ch && IsWindow(ch)) ? static_cast<ULONG_PTR>(GetWindowLongPtrW(ch, GWL_STYLE)) : 0;
            const ULONG_PTR ex_w = (ch && IsWindow(ch)) ? static_cast<ULONG_PTR>(GetWindowLongPtrW(ch, GWL_EXSTYLE)) : 0;
            double dwm_hz = 0.0;
            uint64_t dwm_cref = 0, dwm_disp = 0, dwm_drop = 0;
            {
                TlsBlitStage::DwmFlushFn fn_f = nullptr;
                TlsBlitStage::DwmGetTimingFn fn_t = nullptr;
                TlsBlitStage::resolve_dwm_fns(fn_f, fn_t);
                if (fn_t) {
                    alignas(8) uint8_t ti[320]{};
                    constexpr uint32_t kCb = 292u;
                    std::memcpy(ti, &kCb, 4);
                    if (SUCCEEDED(fn_t(nullptr, ti))) {
                        uint32_t rn = 0, rd = 0;
                        std::memcpy(&rn, ti + 4, 4);
                        std::memcpy(&rd, ti + 8, 4);
                        std::memcpy(&dwm_cref, ti + 12, 8);
                        std::memcpy(&dwm_disp, ti + 204, 8);
                        std::memcpy(&dwm_drop, ti + 228, 8);
                        if (rd > 0) dwm_hz = static_cast<double>(rn) / static_cast<double>(rd);
                    }
                }
            }
            std::fprintf(f, "v3737_dwm_win: canvas=0x%llX cli=%ldx%ld style=0x%llX ex=0x%llX | dwm(hz=%.1f cRef=%llu disp=%llu drop=%llu) | csp_wins(tot=%d hi120=%d lo=%d min_hz=%u)\n",
                static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(ch)),
                crc.right - crc.left, crc.bottom - crc.top,
                static_cast<unsigned long long>(st_w), static_cast<unsigned long long>(ex_w),
                dwm_hz, static_cast<unsigned long long>(dwm_cref), static_cast<unsigned long long>(dwm_disp), static_cast<unsigned long long>(dwm_drop),
                ma.total, ma.hi_hz, ma.lo_hz, ma.min_hz == 999u ? 0u : ma.min_hz);

            // v3.7.38: Engine 71v2 exact tile-diff present stats, exact pixel-diff FPS, slow (>10ms) frame breakdown & slow (>4ms) dispatch breakdown
            {
                const uint64_t ch_t = g_e71_changed_tiles_sum.load(std::memory_order_relaxed);
                const uint64_t to_t = g_e71_total_tiles_sum.load(std::memory_order_relaxed);
                const uint64_t e71n = g_e71_hits.load(std::memory_order_relaxed);
                const double ch_pct = to_t ? (100.0 * static_cast<double>(ch_t) / static_cast<double>(to_t)) : 0.0;
                const double avg_bc = e71n ? (static_cast<double>(g_e71_blt_calls_sum.load(std::memory_order_relaxed)) / static_cast<double>(e71n)) : 0.0;
                std::fprintf(f, "v3738_diff_blit: modes(zero_skip=%llu partial=%llu bbox=%llu full=%llu) bypass(epoch=%llu dirty=%llu clip=%llu fg=%llu tout=%llu motion=%llu) changed_tiles=%.1f%% avg_blts=%.2f\n",
                    static_cast<unsigned long long>(g_e71_zero_skip.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(g_e71_partial_span.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(g_e71_bbox_blt.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(g_e71_full_blt.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(g_e71_bypass_epoch.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(g_e71_bypass_dirty.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(g_e71_bypass_clip.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(g_e71_bypass_fg.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(g_e71_bypass_timeout.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(g_e71_bypass_motion.load(std::memory_order_relaxed)),
                    ch_pct, avg_bc);

                double eu50 = 0, eu90 = 0, ep50 = 0, ep90 = 0, er50 = 0, er90 = 0;
                const uint32_t eun = calc_pct128(g_exact_uniq_ring, eu50, eu90);
                const uint32_t epn = calc_pct128(g_exact_pan_ring,  ep50, ep90);
                const uint32_t ern = calc_pct128(g_exact_part_ring, er50, er90);
                std::fprintf(f, "v3738_exact_fps: uniq_full(n=%u p50=%.2fms/%.1ffps p90=%.2fms/%.1ffps) | pan_full(n=%u p50=%.2fms/%.1ffps p90=%.2fms/%.1ffps) | part_full(n=%u p50=%.2fms/%.1ffps p90=%.2fms/%.1ffps)\n",
                    eun, eu50, (eu50 > 0.05 ? 1000.0 / eu50 : 0.0), eu90, (eu90 > 0.05 ? 1000.0 / eu90 : 0.0),
                    epn, ep50, (ep50 > 0.05 ? 1000.0 / ep50 : 0.0), ep90, (ep90 > 0.05 ? 1000.0 / ep90 : 0.0),
                    ern, er50, (er50 > 0.05 ? 1000.0 / er50 : 0.0), er90, (er90 > 0.05 ? 1000.0 / er90 : 0.0));

                auto print_slow = [&](const char* tag, const SplitStageBucket& sl) {
                    const uint64_t sn = sl.n.load(std::memory_order_relaxed);
                    auto sm = [&](const std::atomic<uint64_t>& a) -> double {
                        return sn ? (static_cast<double>(a.load(std::memory_order_relaxed)) / (static_cast<double>(sn) * 1000.0)) : 0.0;
                    };
                    const double im = sn ? (static_cast<double>(sl.in_msgs.load(std::memory_order_relaxed)) / static_cast<double>(sn)) : 0.0;
                    std::fprintf(f, "v3738_slow_%s(n=%llu gap=%.2f): wait_in=%.2f proc_in=%.2f(cpu=%.2f) wait_paint=%.2f render=%.2f blit=%.2f in_msgs/f=%.1f\n",
                        tag, static_cast<unsigned long long>(sn), sm(sl.gap_us),
                        sm(sl.wait_in_us), sm(sl.proc_in_us), sm(sl.proc_in_cpu_us), sm(sl.wait_paint_us), sm(sl.render_us), sm(sl.blit_us), im);
                };
                print_slow("full", g_slow_full);
                print_slow("med",  g_slow_med);

                auto sd_avg = [](const SlowDispatchCat& c) -> double {
                    const uint64_t n = c.n.load(std::memory_order_relaxed);
                    return n ? (static_cast<double>(c.us_sum.load(std::memory_order_relaxed)) / (static_cast<double>(n) * 1000.0)) : 0.0;
                };
                auto sd_max = [](const SlowDispatchCat& c) -> double {
                    return static_cast<double>(c.max_us.load(std::memory_order_relaxed)) / 1000.0;
                };
                std::fprintf(f, "v3738_slow_dispatch(>0.5ms cpu-busy): mouse(n=%llu avg=%.2f max=%.2f) wt(n=%llu avg=%.2f max=%.2f) m8002(n=%llu avg=%.2f max=%.2f) tmr(n=%llu avg=%.2f max=%.2f last=0x%llX/%.2fms) ncpaint(n=%llu avg=%.2f max=%.2f last=0x%llX/%.2fms) oth(n=%llu avg=%.2f max=%.2f last=0x%X/%.2fms)\n",
                    static_cast<unsigned long long>(g_sdisp_mouse.n.load(std::memory_order_relaxed)), sd_avg(g_sdisp_mouse), sd_max(g_sdisp_mouse),
                    static_cast<unsigned long long>(g_sdisp_wt.n.load(std::memory_order_relaxed)),    sd_avg(g_sdisp_wt),    sd_max(g_sdisp_wt),
                    static_cast<unsigned long long>(g_sdisp_8002.n.load(std::memory_order_relaxed)),  sd_avg(g_sdisp_8002),  sd_max(g_sdisp_8002),
                    static_cast<unsigned long long>(g_sdisp_tmr.n.load(std::memory_order_relaxed)),   sd_avg(g_sdisp_tmr),   sd_max(g_sdisp_tmr),
                    static_cast<unsigned long long>(g_sdisp_last_tmr_id.load(std::memory_order_relaxed)),
                    static_cast<double>(g_sdisp_last_tmr_us.load(std::memory_order_relaxed)) / 1000.0,
                    static_cast<unsigned long long>(g_sdisp_ncpaint.n.load(std::memory_order_relaxed)), sd_avg(g_sdisp_ncpaint), sd_max(g_sdisp_ncpaint),
                    static_cast<unsigned long long>(g_sdisp_last_ncp_hwnd.load(std::memory_order_relaxed)),
                    static_cast<double>(g_sdisp_last_ncp_us.load(std::memory_order_relaxed)) / 1000.0,
                    static_cast<unsigned long long>(g_sdisp_oth.n.load(std::memory_order_relaxed)),   sd_avg(g_sdisp_oth),   sd_max(g_sdisp_oth),
                    g_sdisp_last_oth_msg.load(std::memory_order_relaxed),
                    static_cast<double>(g_sdisp_last_oth_us.load(std::memory_order_relaxed)) / 1000.0);
                std::fprintf(f, "v3740_diag: out_resamp(bil=%llu/%.2fms area=%llu/%.2fms) blit_rects(full=%d,%d:%dx%d med=%d,%d:%dx%d)\n",
                    static_cast<unsigned long long>(g_outside_bil_calls.load(std::memory_order_relaxed)),
                    static_cast<double>(g_outside_bil_us.load(std::memory_order_relaxed)) / 1000.0,
                    static_cast<unsigned long long>(g_outside_area_calls.load(std::memory_order_relaxed)),
                    static_cast<double>(g_outside_area_us.load(std::memory_order_relaxed)) / 1000.0,
                    g_last_full_rect[0].load(std::memory_order_relaxed), g_last_full_rect[1].load(std::memory_order_relaxed),
                    g_last_full_rect[2].load(std::memory_order_relaxed), g_last_full_rect[3].load(std::memory_order_relaxed),
                    g_last_med_rect[0].load(std::memory_order_relaxed),  g_last_med_rect[1].load(std::memory_order_relaxed),
                    g_last_med_rect[2].load(std::memory_order_relaxed),  g_last_med_rect[3].load(std::memory_order_relaxed));
                const uint64_t l72 = g_e72_large_hits.load(std::memory_order_relaxed);
                const uint64_t s72 = g_e72_small_hits.load(std::memory_order_relaxed);
                const uint64_t t72 = l72 + s72;
                const double p72_all = t72 ? (static_cast<double>(g_e72_prep_us.load(std::memory_order_relaxed))    / (static_cast<double>(t72) * 1000.0)) : 0.0;
                const double c72_all = t72 ? (static_cast<double>(g_e72_copy_us.load(std::memory_order_relaxed))    / (static_cast<double>(t72) * 1000.0)) : 0.0;
                const double r72_all = t72 ? (static_cast<double>(g_e72_present_us.load(std::memory_order_relaxed)) / (static_cast<double>(t72) * 1000.0)) : 0.0;
                const double c72_lg  = l72 ? (static_cast<double>(g_e72_large_copy_us.load(std::memory_order_relaxed)) / (static_cast<double>(l72) * 1000.0)) : 0.0;
                const double r72_lg  = l72 ? (static_cast<double>(g_e72_large_pres_us.load(std::memory_order_relaxed)) / (static_cast<double>(l72) * 1000.0)) : 0.0;
                std::fprintf(f, "e72_d3d11_flip: active=0x%llX dcHz=%.1f large=%llu(copy=%.2fms pres=%.2fms tot=%.2fms) small=%llu all(prep=%.2fms copy=%.2fms pres=%.2fms) full_syncs=%llu gdi_ovr=%llu aborts=%llu fail=%u/0x%X | e72v2_gpu_vp: calls=%llu elig=%llu pres=%llu up=%llu lines=%llu(ov_clr=%llu ov_cmp=%llu ov_ln=%llu ov_fill=%llu ov_miss=%llu r_sk=%llu st_grd=%llu) ready=%d rej=0x%X dpi=%.3f\n",
                    static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(g_d3d11_presenter.active_hwnd())),
                    g_d3d11_presenter.query_dcomp_hz(),
                    static_cast<unsigned long long>(l72), c72_lg, r72_lg, c72_lg + r72_lg,
                    static_cast<unsigned long long>(s72), p72_all, c72_all, r72_all,
                    static_cast<unsigned long long>(g_d3d11_presenter.full_syncs_count()),
                    static_cast<unsigned long long>(g_d3d11_presenter.gdi_overlays_count()),
                    static_cast<unsigned long long>(g_d3d11_presenter.aborts_count()),
                    g_d3d11_presenter.last_fail_step(), g_d3d11_presenter.last_fail_hr(),
                    static_cast<unsigned long long>(g_gpu_vp_calls.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(g_gpu_vp_elig.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(g_d3d11_presenter.gpu_vp_presents_count()),
                    static_cast<unsigned long long>(g_d3d11_presenter.gpu_vp_uploads_count()),
                    static_cast<unsigned long long>(g_d3d11_presenter.gpu_vp_lines_count()),
                    static_cast<unsigned long long>(g_gpu_vp_ov_clrs.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(g_gpu_vp_ov_cmps.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(g_gpu_vp_ov_lns.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(g_gpu_vp_ov_fills.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(g_gpu_vp_ov_miss_lns.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(g_gpu_vp_ruler_skips.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(g_d3d11_presenter.stale_vp_guards_count()),
                    g_d3d11_presenter.has_gpu_vp_ready() ? 1 : 0,
                    g_gpu_vp_rej_mask.load(std::memory_order_relaxed),
                    static_cast<double>(g_gpu_vp_last_dpi_x1000.load(std::memory_order_relaxed)) / 1000.0);
                {
                    uint32_t td_un = 0; double td_p50 = 0.0, td_p90 = 0.0;
                    g_topdown_tracer.get_unique_p50_p90(td_un, td_p50, td_p90);
                    const uint64_t tu = g_topdown_tracer.unique_count();
                    const uint64_t td = g_topdown_tracer.dup_count();
                    const double tdup = (tu + td > 0) ? (100.0 * static_cast<double>(td) / static_cast<double>(tu + td)) : 0.0;
                    std::fprintf(f, "v3742_topdown: frames=%u uniq=%llu dup=%llu(%.1f%%) uniq_vp_fps(n=%u p50=%.2fms/%.1ffps p90=%.2fms/%.1ffps)\n",
                        g_topdown_tracer.total_frames(),
                        static_cast<unsigned long long>(tu), static_cast<unsigned long long>(td), tdup,
                        td_un, td_p50, (td_p50 > 0.05 ? 1000.0 / td_p50 : 0.0),
                        td_p90, (td_p90 > 0.05 ? 1000.0 / td_p90 : 0.0));
                    std::fprintf(f, "e41v3_sparse: hits=%llu fallbacks=%llu tiles_skipped=%llu tiles_blended=%llu\n",
                        static_cast<unsigned long long>(g_canvas_mt.e41v2_sparse_hits()),
                        static_cast<unsigned long long>(g_canvas_mt.e41v2_fallbacks()),
                        static_cast<unsigned long long>(g_canvas_mt.e41v2_tiles_skipped()),
                        static_cast<unsigned long long>(g_canvas_mt.e41v2_tiles_blended()));
                    std::fprintf(f, "e73_guide_cache: hits=%llu misses=%llu layers_skipped=%llu layers_replayed=%llu weak_aborts=%llu\n",
                        static_cast<unsigned long long>(g_guide_layer_cache.hits()),
                        static_cast<unsigned long long>(g_guide_layer_cache.misses()),
                        static_cast<unsigned long long>(g_guide_layer_cache.layers_skipped()),
                        static_cast<unsigned long long>(g_guide_layer_cache.layers_replayed()),
                        static_cast<unsigned long long>(g_guide_layer_cache.weak_aborts()));
                    std::fprintf(f, "e74_stylus_uncap: calls=%llu unthrottled=%llu heavy_paced=%llu raw_dup_ts=%llu | e75_ruler: def=%llu fl=%llu chrome_def=%llu fl=%llu | e69v4_defer: def=%llu vbl=%llu rel=%llu | e76_prop: lk=%llu emp=%llu tr=%llu col_h=%llu col_m=%llu | slab_zero: calls=%llu mb=%.1f skip=%llu saved_mb=%.1f e27v3_sk=%llu e27v3_mb=%.1f | e15v17_sub=%llu(try=%llu anc=%u rej=0x%X unc=0x%X) | e39_clean: clr_sk=%llu cmp_sk=%llu | lt_new: lt256=%llu ge256=%llu def=%llu\n",
                        static_cast<unsigned long long>(g_stylus_uncapper.calls()),
                        static_cast<unsigned long long>(g_stylus_uncapper.unthrottled()),
                        static_cast<unsigned long long>(g_stylus_uncapper.heavy_paced()),
                        static_cast<unsigned long long>(g_stylus_uncapper.raw_dup_ts()),
                        static_cast<unsigned long long>(g_ruler_tick_guard.ticks_deferred()),
                        static_cast<unsigned long long>(g_ruler_tick_guard.flushes()),
                        static_cast<unsigned long long>(g_chrome_strip_guard.deferred()),
                        static_cast<unsigned long long>(g_chrome_strip_guard.flushes()),
                        static_cast<unsigned long long>(g_vblank_dirty_pacer.invs_deferred()),
                        static_cast<unsigned long long>(g_vblank_dirty_pacer.vblank_flushes()),
                        static_cast<unsigned long long>(g_vblank_dirty_pacer.release_flushes()),
                        static_cast<unsigned long long>(g_layer_propset_fast.lookups()),
                        static_cast<unsigned long long>(g_layer_propset_fast.empty_skips()),
                        static_cast<unsigned long long>(g_layer_propset_fast.tree_skips()),
                        static_cast<unsigned long long>(g_layer_propset_fast.collect_hits()),
                        static_cast<unsigned long long>(g_layer_propset_fast.collect_misses()),
                        static_cast<unsigned long long>(g_diag_slab_zero_calls.load(std::memory_order_relaxed)),
                        static_cast<double>(g_diag_slab_zero_bytes.load(std::memory_order_relaxed)) / (1024.0 * 1024.0),
                        static_cast<unsigned long long>(g_diag_slab_skip_calls.load(std::memory_order_relaxed)),
                        static_cast<double>(g_diag_slab_saved_bytes.load(std::memory_order_relaxed)) / (1024.0 * 1024.0),
                        static_cast<unsigned long long>(g_diag_e27v3_zero_skips.load(std::memory_order_relaxed)),
                        static_cast<double>(g_diag_e27v3_saved_bytes.load(std::memory_order_relaxed)) / (1024.0 * 1024.0),
                        static_cast<unsigned long long>(g_comp_cache.brush_subfolder_hits()),
                        static_cast<unsigned long long>(g_comp_cache.brush_subfolder_tries()),
                        g_comp_cache.active_layer_ancestors_count(),
                        g_comp_cache.brush_subfolder_rej_mask(),
                        g_comp_cache.brush_subfolder_unc_mask(),
                        static_cast<unsigned long long>(g_tile_clean_table.clear_skips.load(std::memory_order_relaxed)),
                        static_cast<unsigned long long>(g_tile_clean_table.comp_skips.load(std::memory_order_relaxed)),
                        static_cast<unsigned long long>(g_diag_lt_lt256.load(std::memory_order_relaxed)),
                        static_cast<unsigned long long>(g_diag_lt_ge256.load(std::memory_order_relaxed)),
                        static_cast<unsigned long long>(g_diag_lt_def_fill.load(std::memory_order_relaxed)));
                    std::fprintf(f, "e69v5_post: flushes=%llu drain_sk=%llu | e74v2_wt_bridge: pkts=%llu cal=%d(n=%u err=%.1fpx sx=%.4f sy=%.4f) synth=%llu drop=%llu | e77_tl_col: h=%llu m=%llu | e78_find_tr: h=%llu m=%llu | e79_ly_col: h=%llu m=%llu | e80_tl_ov: th=%llu rh=%llu b=%llu neg=%llu(%d,%d) dm=%llu(%d) sl=%llu sm=%llu cx=%llu\n",
                        static_cast<unsigned long long>(g_e69_post_disp_flushes.load(std::memory_order_relaxed)),
                        static_cast<unsigned long long>(g_e69_drain_skips_total.load(std::memory_order_relaxed)),
                        static_cast<unsigned long long>(g_wt_motion_bridge.pkts_peeked()),
                        g_wt_motion_bridge.is_calibrated() ? 1 : 0,
                        g_wt_motion_bridge.cal_samples(),
                        static_cast<double>(g_wt_motion_bridge.last_err_px_x10()) / 10.0,
                        g_wt_motion_bridge.scale_x(),
                        g_wt_motion_bridge.scale_y(),
                        static_cast<unsigned long long>(g_wt_motion_bridge.pan_synth()),
                        static_cast<unsigned long long>(g_wt_motion_bridge.stale_os_dropped()),
                        static_cast<unsigned long long>(g_tl_track_color_cache.hits()),
                        static_cast<unsigned long long>(g_tl_track_color_cache.misses()),
                        static_cast<unsigned long long>(g_tl_find_track_cache.hits()),
                        static_cast<unsigned long long>(g_tl_find_track_cache.misses()),
                        static_cast<unsigned long long>(g_tl_layer_color_cache.hits()),
                        static_cast<unsigned long long>(g_tl_layer_color_cache.misses()),
                        static_cast<unsigned long long>(g_tl_scroll_cache.track_hits()),
                        static_cast<unsigned long long>(g_tl_scroll_cache.ruler_hits()),
                        static_cast<unsigned long long>(g_tl_scroll_cache.rebuilds()),
                        static_cast<unsigned long long>(g_tl_scroll_cache.sk_neg()),
                        g_tl_scroll_cache.last_neg_sx(),
                        g_tl_scroll_cache.last_neg_sy(),
                        static_cast<unsigned long long>(g_tl_scroll_cache.sk_dm()),
                        g_tl_scroll_cache.last_dm(),
                        static_cast<unsigned long long>(g_tl_scroll_cache.sk_slot()),
                        static_cast<unsigned long long>(g_tl_scroll_cache.sk_same()),
                        static_cast<unsigned long long>(g_tl_scroll_cache.sk_ctx()));
                    {
                        FreezeSpikeEntry sp[8]{};
                        uint64_t sp_tot = 0ULL;
                        uint32_t sp_max_us = 0u;
                        const uint32_t sp_n = g_freeze_spikes.snapshot(sp, 8u, sp_tot, sp_max_us);
                        std::fprintf(f, "v3760_freeze_spikes(>=50ms): total=%llu max=%.1fms",
                            static_cast<unsigned long long>(sp_tot),
                            static_cast<double>(sp_max_us) / 1000.0);
                        for (uint32_t i = 0; i < sp_n; ++i) {
                            std::fprintf(f, " | [t=%llu %s msg=0x%X wp=0x%llX w=%.1f c=%.1f]",
                                static_cast<unsigned long long>(sp[i].tick_ms),
                                (sp[i].phase == 2u) ? "E69P" : "DISP",
                                sp[i].msg_id,
                                static_cast<unsigned long long>(sp[i].wparam),
                                static_cast<double>(sp[i].wall_us) / 1000.0,
                                static_cast<double>(sp[i].cpu_us) / 1000.0);
                        }
                        std::fprintf(f, "\n");
                    }
                    std::fprintf(f,
                        "v3762_wt_prox_guard: active=%d stale_ms=%u rec_dn=%llu rec_mv=%llu "
                        "skip(fresh=%llu pendn=%llu qwt=%llu extra=%llu) last(age=%ums flags=0x%X)\n",
                        g_wt_prox_guard.is_active() ? 1 : 0,
                        g_cfg_ext.exp_wt_prox_stale_ms,
                        static_cast<unsigned long long>(g_wt_prox_guard.rec_down()),
                        static_cast<unsigned long long>(g_wt_prox_guard.rec_move()),
                        static_cast<unsigned long long>(g_wt_prox_guard.skip_fresh()),
                        static_cast<unsigned long long>(g_wt_prox_guard.skip_pendn()),
                        static_cast<unsigned long long>(g_wt_prox_guard.skip_queued()),
                        static_cast<unsigned long long>(g_wt_prox_guard.skip_extra()),
                        g_wt_prox_guard.last_rec_age_ms(),
                        g_wt_prox_guard.last_rec_flags());
                    LARGE_INTEGER qf{};
                    QueryPerformanceFrequency(&qf);
                    g_topdown_tracer.maybe_flush_log(paths::topdown_trace_u8(),
                        (qf.QuadPart > 0) ? static_cast<uint64_t>(qf.QuadPart) : 10000000ULL, false);
                    g_slow_pin_rec.maybe_flush_log(paths::slow_pin_trace_u8(), false);
                    g_tool_switch_trace.flush_if_dirty(false);
                    ExpandedAutoActionsEngine::flush_pending_action_logs();
                }
            }
        }
        std::fclose(f);
    }
}

static void flush_smart_fill_bench_log() noexcept;

static DWORD WINAPI wave_b_async_flush_proc(LPVOID) {
    if (!g_wave_b_deactivated.load(std::memory_order_acquire)) {
        paths::rotate_all_append_logs_if_oversized(false);
        write_wave_b_stats_file();
        flush_smart_fill_bench_log();
    }
    g_wave_b_async_busy.store(false, std::memory_order_release);
    return 0;
}

static void flush_wave_b_stats_log(bool force) noexcept {
    if (!g_cfg.enable_stats && !force) return;
    const uint64_t now = GetTickCount64();
    if (!force) {
        if (g_wave_b_deactivated.load(std::memory_order_relaxed)) return;
        const uint64_t prev = g_wave_b_last_flush_ms.load(std::memory_order_relaxed);
        if (now > prev && (now - prev) < 5000ULL) return;
        uint64_t exp = prev;
        if (!g_wave_b_last_flush_ms.compare_exchange_strong(exp, now, std::memory_order_relaxed)) return;
        if (g_wave_b_async_busy.exchange(true, std::memory_order_acq_rel)) return;
        if (!QueueUserWorkItem(&wave_b_async_flush_proc, nullptr, WT_EXECUTEDEFAULT)) {
            g_wave_b_async_busy.store(false, std::memory_order_release);
        }
        return;
    }
    g_wave_b_last_flush_ms.store(now, std::memory_order_relaxed);
    write_wave_b_stats_file();
}

struct SmartFillBenchEntry {
    uint64_t ts_ms = 0;
    int32_t  seed_x = 0;
    int32_t  seed_y = 0;
    int32_t  gap = 0;
    int32_t  is_multi = 0;
    int32_t  used_smart = 0;
    int32_t  behind = 0;
    int32_t  dirty_w = 0;
    int32_t  dirty_h = 0;
    uint32_t flags = 0u;
    int32_t  has_single = 0;
    int32_t  ref_ox = 0;
    int32_t  ref_oy = 0;
    int32_t  ref_w = 0;
    int32_t  ref_h = 0;
    int32_t  rbpp = -1;
    int32_t  abpp = -1;
    uint32_t seed_a = 0u;
    uint32_t rendered_tiles = 0u;
    double   exec_ms = 0.0;
    double   commit_ms = 0.0;
};

static constexpr uint32_t kSfBenchCap = 64u;
static SmartFillBenchEntry g_sf_bench_ring[kSfBenchCap]{};
static std::atomic<uint32_t> g_sf_bench_wr{ 0u };
static std::atomic<uint32_t> g_sf_bench_rd{ 0u };
static SmartFillBenchEntry   g_sf_bench_last_exec{};
static bool                  g_sf_bench_has_exec = false;

static void flush_smart_fill_bench_log() noexcept {
    const uint32_t wr = g_sf_bench_wr.load(std::memory_order_acquire);
    uint32_t rd = g_sf_bench_rd.load(std::memory_order_relaxed);
    if (rd == wr) return;
    if (wr - rd > kSfBenchCap) rd = wr - kSfBenchCap;
    FILE* f = nullptr;
    if (fopen_s(&f, paths::smart_fill_bench_u8(), "ab") == 0 && f) {
        while (rd != wr) {
            const auto& e = g_sf_bench_ring[rd & (kSfBenchCap - 1u)];
            std::fprintf(f,
                "t=%llu engine=%s behind=%d multi=%d single=%d gap=%d flags=0x%X ref_o=(%d,%d) ref=%dx%d bpp=%d/%d seed=(%d,%d) seed_a=%u ren=%u dirty=%dx%d exec_ms=%.3f commit_ms=%.3f total_ms=%.3f\n",
                static_cast<unsigned long long>(e.ts_ms),
                e.used_smart ? "SMART" : "STOCK",
                e.behind, e.is_multi, e.has_single, e.gap, e.flags,
                e.ref_ox, e.ref_oy, e.ref_w, e.ref_h, e.rbpp, e.abpp,
                e.seed_x, e.seed_y, e.seed_a, e.rendered_tiles,
                e.dirty_w, e.dirty_h,
                e.exec_ms, e.commit_ms, e.exec_ms + e.commit_ms);
            ++rd;
        }
        std::fclose(f);
    }
    g_sf_bench_rd.store(rd, std::memory_order_release);
}

static std::atomic<bool> g_sf_bench_flush_busy{ false };

static DWORD WINAPI sf_bench_async_flush_proc(LPVOID) {
    if (!g_wave_b_deactivated.load(std::memory_order_acquire)) {
        flush_smart_fill_bench_log();
    }
    g_sf_bench_flush_busy.store(false, std::memory_order_release);
    return 0;
}

static void queue_smart_fill_bench_flush() noexcept {
    if (g_wave_b_deactivated.load(std::memory_order_relaxed)) return;
    if (g_sf_bench_flush_busy.exchange(true, std::memory_order_acq_rel)) return;
    if (!QueueUserWorkItem(&sf_bench_async_flush_proc, nullptr, WT_EXECUTEDEFAULT)) {
        g_sf_bench_flush_busy.store(false, std::memory_order_release);
    }
}

static BoostSharedPtr* __fastcall detour_flood_fill_execute(
    void*           self,
    BoostSharedPtr* out_sp,
    uint64_t        seed_packed,
    PWRect*         out_dirty_rect
) {
    LARGE_INTEGER t0{}, t1{}, freq{};
    QueryPerformanceCounter(&t0);
    bool used_smart = false;
    BoostSharedPtr* ret = nullptr;
    if (g_live_enabled.load(std::memory_order_relaxed) && g_cfg.feature_smart_fill) {
        if (g_smart_fill.try_execute(self, out_sp, seed_packed, out_dirty_rect, g_cfg, g_cfg_ext, g_stats, g_cfg.enable_stats)) {
            used_smart = true;
            ret = out_sp;
        }
    }
    if (!used_smart) {
        ret = g_orig_flood_fill(self, out_sp, seed_packed, out_dirty_rect);
    }
    QueryPerformanceCounter(&t1);
    QueryPerformanceFrequency(&freq);
    if (g_cfg.enable_stats && freq.QuadPart > 0 && self &&
        !(used_smart && g_smart_fill.last_exec_was_drag_skip())) {
        const auto* ff = reinterpret_cast<const uint8_t*>(self);
        SmartFillBenchEntry e{};
        e.ts_ms = GetTickCount64();
        e.seed_x = static_cast<int32_t>(seed_packed & 0xFFFFFFFFu);
        e.seed_y = static_cast<int32_t>(seed_packed >> 32);
        e.gap = *reinterpret_cast<const int32_t*>(ff + 0x164);
        e.is_multi = (*reinterpret_cast<void* const*>(ff + 0xD8) != nullptr) ? 1 : 0;
        e.used_smart = used_smart ? 1 : 0;
        e.flags = *reinterpret_cast<const uint32_t*>(ff + 0x98);
        e.has_single = (*reinterpret_cast<void* const*>(ff + 0xF8) != nullptr) ? 1 : 0;
        e.ref_ox = *reinterpret_cast<const int32_t*>(ff + 0xD0);
        e.ref_oy = *reinterpret_cast<const int32_t*>(ff + 0xD4);
        if (used_smart) {
            const auto& diag = g_smart_fill.last_exec_diag();
            e.behind         = diag.used_behind;
            e.ref_w          = diag.ref_w;
            e.ref_h          = diag.ref_h;
            e.rbpp           = diag.rbpp;
            e.abpp           = diag.abpp;
            e.seed_a         = (diag.seed_rgba >> 24) & 0xFFu;
            e.rendered_tiles = diag.rendered_tiles;
        } else {
            e.behind = 0;
        }
        if (out_dirty_rect && out_dirty_rect->right > out_dirty_rect->left && out_dirty_rect->bottom > out_dirty_rect->top) {
            e.dirty_w = out_dirty_rect->right - out_dirty_rect->left;
            e.dirty_h = out_dirty_rect->bottom - out_dirty_rect->top;
        }
        e.exec_ms = static_cast<double>(t1.QuadPart - t0.QuadPart) * 1000.0 / static_cast<double>(freq.QuadPart);
        g_sf_bench_last_exec = e;
        g_sf_bench_has_exec = true;
    }
    return ret;
}

static void* resolve_main_tool_mgr_for_modkey_seh() noexcept {
    if (void* cached = g_modkey_tool_mgr.load(std::memory_order_acquire)) {
        return cached;
    }
    using GetMainToolMgrFn = BoostSharedPtr*(__fastcall*)(BoostSharedPtr* out_sp);
    using SpDtorFn         = void(__fastcall*)(BoostSharedPtr* sp);
    auto fn_get  = g_sym_table.helper_fn<GetMainToolMgrFn>("PWToolManager::GetMainToolMgr");
    auto fn_dtor = g_sym_table.helper_fn<SpDtorFn>("SharedPtr::Dtor");
    if (!fn_get || !fn_dtor) return nullptr;
    void* mgr = nullptr;
    BoostSharedPtr sp{ nullptr, nullptr };
    __try {
        fn_get(&sp);
        mgr = sp.ptr;
        if (sp.ctrl) fn_dtor(&sp);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        mgr = nullptr;
    }
    if (mgr) {
        g_modkey_tool_mgr.store(mgr, std::memory_order_release);
    }
    return mgr;
}

static ToolVtableSet current_modkey_tool_vtables() noexcept {
    ToolVtableSet vts{};
    if (g_exe_base == 0ULL) return vts;
    auto vt = [&](const char* name) noexcept -> uintptr_t {
        const uint64_t rva = g_sym_table.vtable_rva(name);
        return rva ? static_cast<uintptr_t>(g_exe_base + rva) : 0u;
    };
    vts.brush_vt       = vt("PWBrushTool");
    vts.copy_stamp_vt  = vt("PWCopyStampTool");
    vts.brush_track_vt = vt("PWBrushTrackingTool");
    vts.fill_vt        = vt("PWFillTool");
    return vts;
}

// CSP PWToolManager modifier_mask bits (verified 5.2.1.0 @ 0x142B15102..0x142B151B6):
//   0x01 = Shift, 0x02 = Ctrl, 0x04 = Alt, 0x08 = Space, 0x10 = Extra.
// Issue #101: PWToolVariant is 0x68 bytes and holds a weak_ptr<PWToolVariantNode> at +0x30/+0x38
// whose tool_id ([node+0xC0]) maps via PWToolManager's [mgr+0x30] RB-tree to the live PWToolBase*.
static uint32_t apply_tool_modifier_mask_rewrites(
    void* table, const BoostSharedPtr* vdata_sp, uint32_t modifier_mask
) noexcept {
    // Fast-path: only masks {0x01, 0x02, 0x03, 0x05} can ever be rewritten.
    if (modifier_mask != 0x01u && modifier_mask != 0x02u && modifier_mask != 0x03u && modifier_mask != 0x05u) {
        return modifier_mask;
    }
    const bool live_and_turbo = g_live_enabled.load(std::memory_order_relaxed) && g_cfg.enabled;
    if (!live_and_turbo) return modifier_mask;

    const auto slp_cfg = current_shift_line_pressure_cfg(true);
    ToolModifierRewritePolicy pol{};
    pol.live_and_turbo_on         = true;
    pol.smart_fill_quick_unfill   = g_cfg_ext.exp_smart_fill_quick_unfill;
    pol.smart_fill_active_session = g_cfg.feature_smart_fill &&
                                    g_cfg_ext.exp_smart_fill_retro_unfill &&
                                    g_smart_fill.has_active_session();
    pol.shift_line_enabled        = slp_cfg.enabled;
    pol.shift_line_angle_snap     = slp_cfg.angle_snap;
    pol.shift_line_snap_mod       = slp_cfg.snap_mod;

    // Skip tool classification completely if no rewrite rule could match this mask.
    const bool could_fill =
        (pol.smart_fill_quick_unfill && modifier_mask == 0x03u) ||
        (pol.smart_fill_active_session && (modifier_mask == 0x01u || modifier_mask == 0x02u));
    const uint32_t snap_combo = 0x01u | ((pol.shift_line_snap_mod == 1u) ? 0x04u : 0x02u);
    const bool could_brush = pol.shift_line_enabled && pol.shift_line_angle_snap && (modifier_mask == snap_combo);
    if (!could_fill && !could_brush) return modifier_mask;

    if (!vdata_sp || !vdata_sp->ptr) return modifier_mask;
    void* mgr = resolve_main_tool_mgr_for_modkey_seh();
    if (!mgr) return modifier_mask;

    const uint8_t kind_flags = g_tool_vdata_resolver.classify(
        mgr, table, vdata_sp->ptr, current_modkey_tool_vtables());
    ToolModifierRewriteKind rw_kind = ToolModifierRewriteKind::None;
    const uint32_t out_mask = compute_tool_modifier_mask_rewrite(kind_flags, modifier_mask, pol, &rw_kind);
    switch (rw_kind) {
        case ToolModifierRewriteKind::BrushAngleSnap:
            g_modkey_brush_snap_rewrites.fetch_add(1u, std::memory_order_relaxed);
            break;
        case ToolModifierRewriteKind::FillQuickUnfill:
            g_modkey_fill_qu_rewrites.fetch_add(1u, std::memory_order_relaxed);
            break;
        case ToolModifierRewriteKind::FillActiveSession:
            g_modkey_fill_sess_rewrites.fetch_add(1u, std::memory_order_relaxed);
            break;
        default:
            break;
    }
    return out_mask;
}

static void __fastcall detour_modifier_lookup_actions(
    void* table, BoostSharedPtr* vdata_byval, uint32_t modifier_mask, void* ctx_vec, void* out_actions
) {
    modifier_mask = apply_tool_modifier_mask_rewrites(table, vdata_byval, modifier_mask);
    g_orig_modifier_lookup_actions(table, vdata_byval, modifier_mask, ctx_vec, out_actions);
}

static int32_t __fastcall detour_modifier_lookup_shift_action(
    void* table, BoostSharedPtr* vdata_byval, uint32_t modifier_mask
) {
    modifier_mask = apply_tool_modifier_mask_rewrites(table, vdata_byval, modifier_mask);
    return g_orig_modifier_lookup_shift_action(table, vdata_byval, modifier_mask);
}

static BoostSharedPtr* __fastcall detour_modifier_resolve_tool_shift(
    void* table, BoostSharedPtr* out_sp, BoostSharedPtr* vdata_byval, uint32_t modifier_mask,
    BoostSharedPtr* variant_mgr_byval, int32_t* out_mode, int32_t* out_flag
) {
    modifier_mask = apply_tool_modifier_mask_rewrites(table, vdata_byval, modifier_mask);
    return g_orig_modifier_resolve_tool_shift(
        table, out_sp, vdata_byval, modifier_mask, variant_mgr_byval, out_mode, out_flag);
}

static void __fastcall detour_fill_commit(
    void*                 fill_tool,
    CspFillCommitParams*  params
) {
    if (!g_comp_cache.has_active_layer_ancestors()) {
        void* cur_layer_px = nullptr;
        void* cur_layer_ctrl = nullptr;
        if (get_active_layer_sp_seh(&cur_layer_px, &cur_layer_ctrl) && cur_layer_px) {
            g_comp_cache.set_active_layer_ancestors(cur_layer_px);
        }
    }
    LARGE_INTEGER t0{}, t1{}, freq{};
    QueryPerformanceCounter(&t0);
    ++t_in_raster_commit_depth;
    g_smart_fill.on_commit_fill_detour(fill_tool, params, g_cfg, g_cfg_ext, g_live_enabled.load(std::memory_order_relaxed));
    --t_in_raster_commit_depth;
    timeline_3d_state().note_raster_tool_commit();
    QueryPerformanceCounter(&t1);
    QueryPerformanceFrequency(&freq);
    if (g_cfg.enable_stats && freq.QuadPart > 0 && g_sf_bench_has_exec) {
        const double cms = static_cast<double>(t1.QuadPart - t0.QuadPart) * 1000.0 / static_cast<double>(freq.QuadPart);
        g_sf_bench_last_exec.commit_ms += cms;
        const int32_t phase = params ? params->commit_phase : 3;
        if (phase == 3 || phase == 0) {
            const uint32_t slot = g_sf_bench_wr.load(std::memory_order_relaxed);
            g_sf_bench_ring[slot & (kSfBenchCap - 1u)] = g_sf_bench_last_exec;
            g_sf_bench_wr.store(slot + 1u, std::memory_order_release);
            g_sf_bench_has_exec = false;
            queue_smart_fill_bench_flush();
            flush_wave_b_stats_log(false);
        }
    }
}

static void wire_smart_fill_host_callbacks() noexcept {
    SmartFillHostCallbacks cbs{};
    cbs.show_hud_fn = [](const wchar_t* msg, uint64_t duration_ms) {
        const HWND hud_ch = reinterpret_cast<HWND>(g_canvas_last_blit_hwnd.load(std::memory_order_relaxed));
        g_playback_scrub.show_brief_hud_message(msg, duration_ms, true, hud_ch, true);
    };
    cbs.invalidate_canvas_fn = []() {
        g_blit_screen_epoch.fetch_add(1, std::memory_order_release);
        const HWND ch = reinterpret_cast<HWND>(g_canvas_last_blit_hwnd.load(std::memory_order_relaxed));
        if (ch && IsWindow(ch)) {
            InvalidateRect(ch, nullptr, FALSE);
        }
    };
    cbs.suppress_redo_capture_fn = [](bool suppress) {
        g_redo_recovery.set_suppress_capture(suppress);
    };
    cbs.notify_cursor_changed_fn = []() {
        notify_csp_cursor_changed();
    };
    cbs.orig_commit_fill = g_orig_fill_commit;
    g_smart_fill.set_host_callbacks(cbs);
}

static void __fastcall detour_brush_merge_alpha15to8(
    void*           stroke,
    BoostSharedPtr* dst_off_sp,
    const int32_t*  rect
) {
    timeline_3d_state().on_brush_dab_write();
    if (g_live_enabled.load(std::memory_order_relaxed) && g_cfg_ext.exp_brush_engine_avx2) {
        if (g_brush_merge_turbo.try_run_seh(stroke, dst_off_sp, rect)) {
            flush_wave_b_stats_log(false);
            return;
        }
    }
    g_orig_brush_merge(stroke, dst_off_sp, rect);
}

static BOOL WINAPI iat_GetPointerDeviceRects(HANDLE device, RECT* pointerDeviceRect, RECT* displayRect) {
    const bool en = g_live_enabled.load(std::memory_order_relaxed) && g_cfg_ext.exp_brush_engine_avx2;
    const BOOL ok = g_win_ink_cache.get_device_rects(g_orig_GetPointerDeviceRects, device, pointerDeviceRect, displayRect, en);
    if (en) flush_wave_b_stats_log(false);
    return ok;
}

static BOOL WINAPI iat_GetPointerDeviceProperties(HANDLE device, UINT32* propertyCount, POINTER_DEVICE_PROPERTY* pointerProperties) {
    const bool en = g_live_enabled.load(std::memory_order_relaxed) && g_cfg_ext.exp_brush_engine_avx2;
    const BOOL ok = g_win_ink_cache.get_device_properties(g_orig_GetPointerDeviceProps, device, propertyCount, pointerProperties, en);
    if (en) flush_wave_b_stats_log(false);
    return ok;
}

static void __fastcall detour_mipmap_downsample_8bit(
    void*   dst_acc,
    void*   src_acc,
    int32_t dst_w,
    int32_t dst_h,
    int32_t shift
) {
    ScopedCanvasViewportOp vp_guard;
    if (g_live_enabled.load(std::memory_order_relaxed) && g_cfg_ext.exp_mipmap_avx2) {
        if (g_mipmap_turbo.try_run_seh(dst_acc, src_acc, dst_w, dst_h, shift)) {
            flush_wave_b_stats_log(false);
            return;
        }
    }
    g_orig_mipmap_ds(dst_acc, src_acc, dst_w, dst_h, shift);
}

static void __fastcall detour_tl_playhead_invalidate(void* panel, int32_t update_flag) {
    g_tl_scroll_cache.bump_epoch();
    if (g_timeline_gpu.engaged()) {
        // Engine 83 PR 2 (P1-4): no Engine 65 strip invalidation while the GPU Timeline owns the draws.
        g_tl_ui_turbo.reset_tracking();
        g_orig_tl_inv_playhead(panel, update_flag);
        return;
    }
    if (g_live_enabled.load(std::memory_order_relaxed) && g_cfg_ext.exp_timeline_ui_turbo) {
        const bool is_playing = (g_stats.playback_active_timers.load(std::memory_order_relaxed) > 0);
        const uint64_t fbits = timeline_3d_state().read_frame_bits_seh(is_playing, true);
        double cur_f = -1.0;
        if (fbits != Timeline3DState::kNoFrame) {
            std::memcpy(&cur_f, &fbits, sizeof(cur_f));
        }
        const bool loop_active = g_temp_loop.is_loop_active(g_cfg, g_cfg_ext);
        if (g_tl_ui_turbo.try_invalidate_playhead_strip_seh(panel, update_flag, cur_f, loop_active)) {
            flush_wave_b_stats_log(false);
            return;
        }
    } else {
        g_tl_ui_turbo.reset_tracking();
    }
    g_orig_tl_inv_playhead(panel, update_flag);
}

static float __fastcall detour_icc_trc_apply(void* curve, float x) {
    const bool en = g_live_enabled.load(std::memory_order_relaxed) && g_cfg_ext.exp_color_math_avx2;
    const float y = g_icc_trc_turbo.apply_cached(g_orig_icc_trc, curve, x, en);
    if (en) {
        static thread_local uint32_t tl_icc_tick = 0;
        if ((++tl_icc_tick & 4095u) == 0u) flush_wave_b_stats_log(false);
    }
    return y;
}

static int32_t __fastcall detour_draw_tl_cel_label(
    CelBoostSharedPtr* dst_off_sp,
    int32_t            x0,
    int32_t            y0,
    int32_t            x1,
    int32_t            y1,
    const void*        text_pwstr,
    void*              font,
    uint32_t           align_flags,
    uint32_t           text_flags,
    const void*        color1,
    const void*        color2
) {
    ScopedPureUiOverlayOp vp_guard;
    const bool en = g_live_enabled.load(std::memory_order_relaxed) && g_cfg_ext.exp_timeline_cel_cache;
    const DWORD ui_tid = g_ui_tid.load(std::memory_order_relaxed);
    const bool is_ui = (ui_tid != 0 && GetCurrentThreadId() == ui_tid);
    const int32_t ret = g_cel_label_cache.draw_cached(
        g_orig_draw_tl_cel_label, dst_off_sp, x0, y0, x1, y1,
        text_pwstr, font, align_flags, text_flags, color1, color2, en, is_ui);
    if (en) {
        static thread_local uint32_t tl_cel_tick = 0;
        if ((++tl_cel_tick & 63u) == 0u) flush_wave_b_stats_log(false);
    }
    return ret;
}

static void __fastcall detour_vp_bilinear_scanline(
    void*          dst_lock,
    const int32_t* dst_rect,
    const int32_t* dst_offset,
    void*          src_lock,
    const double*  matrix6,
    const void*    bg_info,
    int32_t        filter_size,
    int32_t        clamp_mode,
    int32_t        half_pixel_center
) {
    rb_mark_pfor_bit(4u);
    ScopedRbSubTimer rb_sub(&tl_rf.top_vp_ticks);
    ScopedPureUiOverlayOp vp_guard;
    if (g_live_enabled.load(std::memory_order_relaxed) && g_cfg_ext.exp_viewport_bilinear_scanline) {
        if (g_vp_bilinear_scanline.try_run(dst_lock, dst_rect, dst_offset, src_lock, matrix6,
                                           bg_info, filter_size, clamp_mode, half_pixel_center)) {
            return;
        }
    }
    g_orig_vp_bilinear_scanline(dst_lock, dst_rect, dst_offset, src_lock, matrix6,
                                bg_info, filter_size, clamp_mode, half_pixel_center);
}

static void __fastcall detour_vp_areabox_scanline(
    void*          dst_lock,
    const int32_t* dst_rect,
    const int32_t* dst_offset,
    void*          src_lock,
    const double*  matrix6,
    const void*    bg_info,
    int32_t        filter_size,
    int32_t        clamp_mode,
    int32_t        half_pixel_center
) {
    rb_mark_pfor_bit(8u);
    ScopedRbSubTimer rb_sub(&tl_rf.top_vp_ticks);
    ScopedPureUiOverlayOp vp_guard;
    if (g_live_enabled.load(std::memory_order_relaxed) && g_cfg_ext.exp_viewport_areabox_scanline) {
        if (g_vp_areabox_scanline.try_run(dst_lock, dst_rect, dst_offset, src_lock, matrix6,
                                          bg_info, filter_size, clamp_mode, half_pixel_center)) {
            return;
        }
    }
    g_orig_vp_areabox_scanline(dst_lock, dst_rect, dst_offset, src_lock, matrix6,
                               bg_info, filter_size, clamp_mode, half_pixel_center);
}

static void __fastcall detour_vp_areabox_downscale(
    void*          dst_lock,
    const int32_t* dst_rect,
    const int32_t* dst_offset,
    void*          src_lock,
    const double*  matrix6,
    const void*    bg_info,
    int32_t        filter_size,
    int32_t        clamp_mode,
    int32_t        half_pixel_center
) {
    rb_mark_pfor_bit(8u);
    ScopedRbSubTimer rb_sub(&tl_rf.top_vp_ticks);
    ScopedPureUiOverlayOp vp_guard;
    if (g_live_enabled.load(std::memory_order_relaxed) && g_cfg_ext.exp_viewport_areabox_scanline) {
        if (g_vp_areabox_downscale.try_run(dst_lock, dst_rect, dst_offset, src_lock, matrix6,
                                           bg_info, filter_size, clamp_mode, half_pixel_center)) {
            return;
        }
    }
    g_orig_vp_areabox_downscale(dst_lock, dst_rect, dst_offset, src_lock, matrix6,
                                bg_info, filter_size, clamp_mode, half_pixel_center);
}

static uint64_t __fastcall detour_apply_workspace(void* ur_app, void* a2, int32_t a3, void* a4) {
    static bool s_first_apply = true;
    const bool is_first_gen0 = s_first_apply && (g_my_generation == 0);
    if (s_first_apply) {
        s_first_apply = false;
    }
    if (is_first_gen0) {
        const bool ok = g_features_panel.register_native_palette_before_workspace(ur_app, g_cfg);
        if (ok) {
            char buf[256]{};
            std::snprintf(buf, sizeof(buf),
                "[CSP-Turbo v3.4.2] Native CSP Dockable Palette registered: Window -> CSP Turbo (palettekindcspturbo, menu_diag=0x%X, idx=%d, win_total=%d).",
                g_features_panel.reg_diag_flags(), g_features_panel.window_menu_insert_idx(), g_features_panel.window_menu_total_count());
            log_init(buf);
        } else {
            log_init("[CSP-Turbo v3.4.2] Native CSP Dockable Palette registration skipped; standalone fallback active.");
        }
        const bool ok_studio = g_expanded_actions.register_native_palette_before_workspace(ur_app);
        const bool ok_hist   = g_file_history.register_native_palette_before_workspace(ur_app);
        const bool ok_redo   = g_redo_recovery.register_native_palette_before_workspace(ur_app);
        {
            char buf2[256]{};
            std::snprintf(buf2, sizeof(buf2),
                "[CSP-Turbo v3.8.0] Native CSP Dockable Tool Palettes: Actions+ Studio=%s, Time-Travel History=%s, Redo Recovery=%s.",
                ok_studio ? "REGISTERED" : "fallback", ok_hist ? "REGISTERED" : "fallback", ok_redo ? "REGISTERED" : "fallback");
            log_init(buf2);
        }
    }

    // Issue #115: Always sanitize any legacy nested-PWDock dockplacement blob BEFORE
    // stock URApp::ApplyWorkspace runs, so CSP 5.2.1.0 DeserializeDock (0x1C51A63)
    // never triggers a factory-default workspace reset — even in Stock Mode!
    uint64_t ret = 0;
    std::vector<uint8_t> sanitized_blob;
    uint32_t extracted_splits = 0;
    bool called_sanitized = false;
    if (a2 && g_vertical_panel_dock.prepare_workspace_load_blob(a2, sanitized_blob, extracted_splits)) {
        called_sanitized = g_vertical_panel_dock.call_apply_workspace_with_sanitized_bytes(
            g_orig_apply_workspace, ur_app, sanitized_blob, a3, a4, ret);
        if (called_sanitized) {
            char dbuf[192]{};
            std::snprintf(dbuf, sizeof(dbuf),
                "[VPANEL] Sanitized legacy nested-PWDock workspace blob on load (%zu B, extracted %u split(s)).",
                sanitized_blob.size(), static_cast<unsigned>(extracted_splits));
            log_init(dbuf);
        }
    }
    if (!called_sanitized) {
        ret = g_orig_apply_workspace(ur_app, a2, a3, a4);
    }

    if (is_first_gen0) {
        g_features_panel.on_after_first_workspace_applied(g_cfg);
        g_expanded_actions.on_after_first_workspace_applied();
        g_file_history.on_after_first_workspace_applied();
        g_redo_recovery.on_after_first_workspace_applied();
    }
    g_cmdbar_groups.on_workspace_applied(current_cmdbar_groups_cfg());
    g_brush_size_lock.invalidate_screen_rect();
    g_vertical_panel_dock.on_workspace_applied();
    return ret;
}

static uint64_t __fastcall detour_save_dock_placement_blob(void* ur_app, void* out_pwdata) {
    const uint64_t ret = g_orig_save_dock_placement(ur_app, out_pwdata);
    if (ret != 0 && out_pwdata) {
        g_vertical_panel_dock.on_after_save_dock_placement_blob(out_pwdata);
    }
    return ret;
}

static int install_all_hooks(HMODULE hMain, uint8_t* base, bool is_hot_reload);

static AutoBenchCallbacks make_autobench_callbacks() noexcept {
    AutoBenchCallbacks cb{};
    cb.get_main_hwnd = []() noexcept -> HWND {
        HWND h = reinterpret_cast<HWND>(g_stats.main_hwnd_seen.load(std::memory_order_relaxed));
        if (h && IsWindow(h)) return h;
        return reinterpret_cast<HWND>(g_canvas_last_blit_hwnd.load(std::memory_order_relaxed));
    };
    cb.get_canvas_hwnd = []() noexcept -> HWND {
        HWND h = reinterpret_cast<HWND>(g_canvas_last_blit_hwnd.load(std::memory_order_relaxed));
        if (h && IsWindow(h)) return h;
        return reinterpret_cast<HWND>(g_stats.main_hwnd_seen.load(std::memory_order_relaxed));
    };
    cb.get_timeline_rect = [](RECT* out_rc, bool* out_valid) noexcept {
        if (!out_rc || !out_valid) return;
        *out_valid = g_temp_loop.get_layout_rect(*out_rc);
    };
    cb.get_status_summary = [](char* buf, size_t cap) noexcept {
        std::snprintf(buf, cap,
            "ver=%s gen=%u live=%d e72_flip=%d(active=0x%llX pres=%llu) e69_pacer=%d e73_guide=%d e74_brush=%d smooth=%d tl_ui=%d tl_cel=%d",
            kTurboVersionStr,
            static_cast<unsigned>(g_my_generation),
            g_live_enabled.load(std::memory_order_relaxed) ? 1 : 0,
            g_cfg_ext.exp_viewport_d3d11_flip ? 1 : 0,
            static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(g_d3d11_presenter.active_hwnd())),
            static_cast<unsigned long long>(g_d3d11_presenter.presents_count()),
            g_cfg_ext.exp_viewport_120fps_pacer ? 1 : 0,
            g_cfg_ext.exp_guide_layer_cache ? 1 : 0,
            g_cfg_ext.exp_brush_draw_turbo ? 1 : 0,
            g_cfg.smooth_zoom_rotate ? 1 : 0,
            g_cfg_ext.exp_timeline_ui_turbo ? 1 : 0,
            g_cfg_ext.exp_timeline_cel_cache ? 1 : 0
        );
    };
    cb.set_toggle = [](const char* key, int val, char* resp, size_t resp_cap) noexcept {
        const bool b = (val != 0);
        bool ok = true;
        if (std::strcmp(key, "live_enabled") == 0) {
            apply_live_toggle(b, false);
            g_gpu_playback.configure(
                b && g_cfg_ext.exp_gpu_playback,
                g_cfg_ext.gpu_playback_vram_mb,
                g_cfg_ext.gpu_playback_first_frame_ms,
                g_d3d11_presenter,
                g_cfg_ext.gpu_playback_feature_mask,
                g_cfg_ext.gpu_playback_lut_vram_mb,
                g_cfg_ext.gpu_playback_mat_budget_ms
            );
        }
        else if (std::strcmp(key, "exp_viewport_d3d11_flip") == 0) g_cfg_ext.exp_viewport_d3d11_flip = b;
        else if (std::strcmp(key, "exp_viewport_120fps_pacer") == 0) g_cfg_ext.exp_viewport_120fps_pacer = b;
        else if (std::strcmp(key, "exp_viewport_fast_blit") == 0) g_cfg_ext.exp_viewport_fast_blit = b;
        else if (std::strcmp(key, "exp_brush_draw_turbo") == 0)   g_cfg_ext.exp_brush_draw_turbo = b;
        else if (std::strcmp(key, "exp_guide_layer_cache") == 0)  g_cfg_ext.exp_guide_layer_cache = b;
        else if (std::strcmp(key, "smooth_zoom_rotate") == 0)     g_cfg.smooth_zoom_rotate = b;
        else if (std::strcmp(key, "exp_timeline_ui_turbo") == 0)  g_cfg_ext.exp_timeline_ui_turbo = b;
        else if (std::strcmp(key, "exp_timeline_cel_cache") == 0) g_cfg_ext.exp_timeline_cel_cache = b;
        else if (std::strcmp(key, "exp_bicubic_resample_avx2") == 0) g_cfg_ext.exp_bicubic_resample_avx2 = b;
        else if (std::strcmp(key, "exp_gpu_bicubic_resample") == 0) {
            g_cfg_ext.exp_gpu_bicubic_resample = b;
            if (!b) g_gpu_bicubic.reset_caches();
        }
        else if (std::strcmp(key, "exp_gpu_playback") == 0) {
            g_cfg_ext.exp_gpu_playback = b;
            g_gpu_playback.configure(
                g_live_enabled.load(std::memory_order_relaxed) && b,
                g_cfg_ext.gpu_playback_vram_mb,
                g_cfg_ext.gpu_playback_first_frame_ms,
                g_d3d11_presenter,
                g_cfg_ext.gpu_playback_feature_mask,
                g_cfg_ext.gpu_playback_lut_vram_mb,
                g_cfg_ext.gpu_playback_mat_budget_ms
            );
        }
        else ok = false;
        if (ok) {
            HWND ch = reinterpret_cast<HWND>(g_canvas_last_blit_hwnd.load(std::memory_order_relaxed));
            if (!ch || !IsWindow(ch)) {
                ch = reinterpret_cast<HWND>(g_stats.main_hwnd_seen.load(std::memory_order_relaxed));
            }
            if (ch && IsWindow(ch)) {
                PostMessageW(ch, WM_NULL, 0, 0);
                InvalidateRect(ch, nullptr, FALSE);
            }
            std::snprintf(resp, resp_cap, "OK set %s=%d", key, b ? 1 : 0);
        } else {
            std::snprintf(resp, resp_cap, "ERR unknown toggle %s", key);
        }
    };
    cb.flush_telemetry = []() noexcept {
        flush_wave_b_stats_log(true);
        LARGE_INTEGER qf{};
        QueryPerformanceFrequency(&qf);
        const uint64_t freq = (qf.QuadPart > 0) ? static_cast<uint64_t>(qf.QuadPart) : 10000000ULL;
        g_topdown_tracer.maybe_flush_log(paths::topdown_trace_u8(), freq, true);
        g_slow_pin_rec.maybe_flush_log(paths::slow_pin_trace_u8(), true);
        g_tool_switch_trace.flush_if_dirty(true);
        ExpandedAutoActionsEngine::flush_pending_action_logs();
    };
    cb.start_hotspot_burst = [](const char* out_path, uint32_t max_samples, uint32_t timeout_ms, bool any_msg) noexcept {
        DWORD tid = g_canvas_blit_tid.load(std::memory_order_relaxed);
        if (tid == 0) tid = g_ui_tid.load(std::memory_order_relaxed);
        g_wmpaint_sampler.launch_custom(tid, g_exe_base, out_path, max_samples, timeout_ms, any_msg);
    };
    cb.stop_hotspot_burst = []() noexcept {
        g_wmpaint_sampler.stop_and_wait();
    };
    cb.run_cold_play_bench = [](const char* name, int do_profile, int dump_frames, char* resp, size_t resp_cap) noexcept {
        HWND mh = reinterpret_cast<HWND>(g_stats.main_hwnd_seen.load(std::memory_order_relaxed));
        if (!mh || !IsWindow(mh)) {
            std::snprintf(resp, resp_cap, "ERR cold_play_bench: no main_hwnd\n");
            return;
        }
        // Snapshot before counters
        const uint64_t s0_starts     = g_play_start_stats.starts.load(std::memory_order_relaxed);
        const uint64_t s0_c_hits     = g_stats.comp_cache_hits.load(std::memory_order_relaxed);
        const uint64_t s0_c_miss     = g_stats.comp_cache_misses.load(std::memory_order_relaxed);
        const uint64_t s0_c_ev       = g_stats.comp_cache_evictions.load(std::memory_order_relaxed);
        const uint64_t s0_dir_tiles  = g_stats.direct_render_tiles.load(std::memory_order_relaxed);
        const uint64_t s0_dir_fb     = g_stats.direct_render_fallbacks.load(std::memory_order_relaxed);
        const uint64_t s0_pfor_calls = g_stats.parallel_for_calls.load(std::memory_order_relaxed);
        const uint64_t s0_pfor_items = g_stats.parallel_for_items.load(std::memory_order_relaxed);
        const uint64_t s0_pfor_nest  = g_stats.parallel_for_nested_inline.load(std::memory_order_relaxed);
        const uint64_t s0_comp_tot   = g_stats.total_calls.load(std::memory_order_relaxed);
        const uint64_t s0_comp_byp   = g_stats.bypass_stock_calls.load(std::memory_order_relaxed);
        const uint64_t s0_ttas_sp    = g_stats.spinlock_fast_spins.load(std::memory_order_relaxed);
        const uint64_t s0_ttas_yld   = g_stats.spinlock_yield_fallbacks.load(std::memory_order_relaxed);
        const uint64_t s0_slab_h     = g_stats.slab_pool_hits.load(std::memory_order_relaxed);
        const uint64_t s0_slab_m     = g_stats.slab_pool_misses.load(std::memory_order_relaxed);
        const uint64_t s0_mip_c      = g_mipmap_turbo.calls.load(std::memory_order_relaxed);
        const uint64_t s0_mip_px     = g_mipmap_turbo.out_pixels.load(std::memory_order_relaxed);
        const uint64_t s0_swap_c     = g_swap_fast_zlib_calls.load(std::memory_order_relaxed);
        const uint64_t s0_swap_b     = g_swap_fast_zlib_raw_bytes.load(std::memory_order_relaxed);
        const uint64_t s0_vpn_c      = g_stats.viewport_nearest_calls.load(std::memory_order_relaxed);
        const uint64_t s0_vpn_px     = g_stats.viewport_nearest_pixels.load(std::memory_order_relaxed);
        const uint64_t s0_vpb_c      = g_vp_bilinear_scanline.calls();
        const uint64_t s0_vpb_px     = g_vp_bilinear_scanline.pixels();
        const uint64_t s0_bil_c      = g_stats.bilinear_resample_calls.load(std::memory_order_relaxed);
        const uint64_t s0_bil_px     = g_stats.bilinear_resample_pixels.load(std::memory_order_relaxed);
        const uint64_t s0_bic_c      = g_bicubic_resample.calls.load(std::memory_order_relaxed);
        const uint64_t s0_bic_px     = g_bicubic_resample.pixels.load(std::memory_order_relaxed);
        const uint64_t s0_bic_fb     = g_bicubic_resample.fallbacks.load(std::memory_order_relaxed);
        const uint64_t s0_bic_op     = g_bicubic_resample.opaque_px.load(std::memory_order_relaxed);
        const uint64_t s0_bic_tr     = g_bicubic_resample.trans_px.load(std::memory_order_relaxed);
        const uint64_t s0_bic_mx     = g_bicubic_resample.mixed_px.load(std::memory_order_relaxed);
        const uint64_t s0_rr_c       = g_resample_rect.calls.load(std::memory_order_relaxed);
        const uint64_t s0_rr_mt      = g_resample_rect.mt_dispatches.load(std::memory_order_relaxed);
        const uint64_t s0_rr_px      = g_resample_rect.pixels.load(std::memory_order_relaxed);
        const uint64_t s0_rr_op      = g_resample_rect.opaque_px.load(std::memory_order_relaxed);
        const uint64_t s0_rr_tr      = g_resample_rect.trans_px.load(std::memory_order_relaxed);
        const uint64_t s0_rr_mx      = g_resample_rect.mixed_px.load(std::memory_order_relaxed);
        const uint64_t s0_rr_fb      = g_resample_rect.fallbacks.load(std::memory_order_relaxed);
        if (name && std::strncmp(name, "coldvram", 8) == 0) {
            g_gpu_bicubic.reset_caches();
            g_cold_bench_reset_gp_vram.store(true, std::memory_order_release);
        }
        const uint64_t s0_gp_frames  = g_gpu_playback.stats.frames_rendered.load(std::memory_order_relaxed);
        const uint64_t s0_gp_fb      = g_gpu_playback.stats.frames_fallback.load(std::memory_order_relaxed);
        const uint64_t s0_gp_disp    = g_gpu_playback.stats.tiles_dispatched.load(std::memory_order_relaxed);
        const uint64_t s0_gp_skip    = g_gpu_playback.stats.tiles_skipped.load(std::memory_order_relaxed);
        const uint64_t s0_gp_up      = g_gpu_playback.stats.tiles_uploaded.load(std::memory_order_relaxed);
        const uint64_t s0_gp_pre     = g_gpu_playback.stats.prefix_memo_hits.load(std::memory_order_relaxed);
        const uint64_t s0_gp_fld     = g_gpu_playback.stats.folder_memo_hits.load(std::memory_order_relaxed);
        const uint64_t s0_gp_occ     = g_gpu_playback.stats.occluded_ops.load(std::memory_order_relaxed);
        const uint64_t s0_gp_resamp  = g_gpu_playback.stats.resample_jobs.load(std::memory_order_relaxed);
        const uint64_t s0_gp_reuse   = g_gpu_playback.stats.same_frame_reuses.load(std::memory_order_relaxed);
        const uint64_t s0_gp_pkick   = g_gpu_playback.stats.async_preplan_kicks.load(std::memory_order_relaxed);
        const uint64_t s0_gp_phit    = g_gpu_playback.stats.async_preplan_hits.load(std::memory_order_relaxed);
        const uint64_t s0_gp_scache  = g_gpu_playback.stats.surface_cache_hits.load(std::memory_order_relaxed);
        const uint64_t s0_tl_emits   = g_stats.timeline_emit_frames.load(std::memory_order_relaxed);
        char gp_parity_bmp[512]{};
        if (dump_frames != 0) {
            std::snprintf(gp_parity_bmp, sizeof(gp_parity_bmp), "%s\\%s_gp_f0.bmp", paths::autobench_out_dir_u8(), name ? name : "cold");
            g_gpu_playback.request_parity_dump(gp_parity_bmp);
        }
        const uint64_t s0_rp_warm    = g_resample_pool.warm_wakes();
        const uint64_t s0_rp_cold    = g_resample_pool.cold_wakes();
        const uint64_t s0_gpu_c      = g_gpu_bicubic.calls_handled.load(std::memory_order_relaxed);
        const uint64_t s0_gpu_disp   = g_gpu_bicubic.gpu_dispatches.load(std::memory_order_relaxed);
        const uint64_t s0_gpu_rhit   = g_gpu_bicubic.ring_hits.load(std::memory_order_relaxed);
        const uint64_t s0_gpu_vhit   = g_gpu_bicubic.tile_vram_hits.load(std::memory_order_relaxed);
        const uint64_t s0_gpu_vup    = g_gpu_bicubic.tile_vram_uploads.load(std::memory_order_relaxed);
        const uint64_t s0_gpu_vev    = g_gpu_bicubic.tile_vram_evictions.load(std::memory_order_relaxed);
        const uint64_t s0_gpu_fb     = g_gpu_bicubic.fallbacks.load(std::memory_order_relaxed);
        const uint64_t s0_gpu_px     = g_gpu_bicubic.pixels_served.load(std::memory_order_relaxed);
        const uint64_t s0_fill_c     = g_stats.tile_fill_avx2_calls.load(std::memory_order_relaxed);
        const uint64_t s0_comp_mt_c  = g_stats.composite_rect_mt_calls.load(std::memory_order_relaxed);
        const uint64_t s0_copy_mt_c  = g_stats.copy_rect_mt_calls.load(std::memory_order_relaxed);
        uint64_t s0_mode_qpc[32]{}, s0_mode_px[32]{};
        for (int m = 0; m < 32; ++m) {
            s0_mode_qpc[m] = g_stats.mode_qpc_ticks[m].load(std::memory_order_relaxed);
            s0_mode_px[m]  = g_stats.mode_pixels[m].load(std::memory_order_relaxed);
        }

        // Optional 250Hz full-process (UI + active workers) hotspot profiler thread
        struct ProfThreadCtx {
            wchar_t path[512]{};
            DWORD   ui_tid = 0;
            uint64_t samples = 0;
        } pctx{};
        char prof_u8[512]{};
        HANDLE h_prof = nullptr;
        g_cold_bench_prof_cancel.store(false, std::memory_order_release);
        if (do_profile != 0 && !g_profiler.is_running()) {
            std::snprintf(prof_u8, sizeof(prof_u8), "%s\\%s_profile.log", paths::autobench_out_dir_u8(), name ? name : "cold");
            MultiByteToWideChar(CP_UTF8, 0, prof_u8, -1, pctx.path, 512);
            pctx.ui_tid = g_ui_tid.load(std::memory_order_relaxed);
            if (pctx.ui_tid == 0) pctx.ui_tid = g_canvas_blit_tid.load(std::memory_order_relaxed);
            h_prof = CreateThread(nullptr, 0, [](LPVOID arg) -> DWORD {
                auto* pc = reinterpret_cast<ProfThreadCtx*>(arg);
                pc->samples = g_profiler.run_capture(
                    pc->path, 60u, pc->ui_tid, GetCurrentThreadId(),
                    g_stop_flusher, g_cold_bench_prof_cancel, g_exe_base
                );
                return 0;
            }, &pctx, 0, nullptr);
            Sleep(20);
        }

        if (GetForegroundWindow() != mh) {
            SetForegroundWindow(mh);
            Sleep(30);
        }
        std::snprintf(g_cold_bench_dump_prefix, sizeof(g_cold_bench_dump_prefix), "%s", name ? name : "cold");
        g_cold_bench_dump_summary[0] = '\0';
        g_cold_bench_dump_frames.store(dump_frames != 0, std::memory_order_release);
        g_cold_bench_ui_req.store(1, std::memory_order_release);
        PostMessageW(mh, WM_NULL, 0, 0);

        bool completed = false;
        const uint64_t t_wait0 = GetTickCount64();
        while (!g_stop_flusher.load(std::memory_order_relaxed) && (GetTickCount64() - t_wait0 < 7200000ULL)) {
            if (g_play_start_stats.starts.load(std::memory_order_acquire) > s0_starts) {
                completed = true;
                break;
            }
            Sleep(25);
        }

        g_cold_bench_prof_cancel.store(true, std::memory_order_release);
        if (h_prof) {
            WaitForSingleObject(h_prof, 10000);
            CloseHandle(h_prof);
        }

        // Stop playback cleanly so CSP returns to idle (only if PlayStartCmd actually completed!)
        // When `name` contains "play10s" or "play5s" or "play3s" (or "gpuplay"), measure sustained real-time playback FPS first!
        uint64_t sustain_ms = 0ULL;
        uint64_t sustain_frames = 0ULL;
        uint64_t sustain_emits = 0ULL;
        if (completed) {
            uint64_t hold_ms = 120ULL;
            if (name && std::strstr(name, "play10s") != nullptr)      hold_ms = 10200ULL;
            else if (name && std::strstr(name, "play5s") != nullptr)  hold_ms = 5200ULL;
            else if (name && std::strstr(name, "play3s") != nullptr)  hold_ms = 3200ULL;
            else if (name && std::strstr(name, "gpuplay") != nullptr) hold_ms = 3200ULL;
            const uint64_t ts0 = GetTickCount64();
            const uint64_t sf0 = g_gpu_playback.stats.frames_rendered.load(std::memory_order_relaxed);
            const uint64_t se0 = g_stats.timeline_emit_frames.load(std::memory_order_relaxed);
            Sleep(static_cast<DWORD>(hold_ms));
            sustain_ms     = GetTickCount64() - ts0;
            sustain_frames = g_gpu_playback.stats.frames_rendered.load(std::memory_order_relaxed) - sf0;
            sustain_emits  = g_stats.timeline_emit_frames.load(std::memory_order_relaxed) - se0;
            g_cold_bench_ui_req.store(2, std::memory_order_release);
            PostMessageW(mh, WM_NULL, 0, 0);
            Sleep(180);
        }

        if (!completed) {
            std::snprintf(resp, resp_cap, "ERR cold_play_bench timeout waiting for PlayStartCmd\n");
            return;
        }

        const double tot_ms  = static_cast<double>(g_play_start_stats.last_total_us.load(std::memory_order_relaxed)) / 1000.0;
        const double pre_ms  = static_cast<double>(g_play_start_stats.last_preloop_us.load(std::memory_order_relaxed)) / 1000.0;
        const double loop_ms = static_cast<double>(g_play_start_stats.last_loop_us.load(std::memory_order_relaxed)) / 1000.0;
        const double post_ms = static_cast<double>(g_play_start_stats.last_postloop_us.load(std::memory_order_relaxed)) / 1000.0;
        const double ctrl_ms = static_cast<double>(g_play_start_stats.last_ctrl_start_us.load(std::memory_order_relaxed)) / 1000.0;
        const uint64_t f     = g_play_start_stats.last_frames.load(std::memory_order_relaxed);
        const int32_t  clr   = g_play_start_stats.last_clear_flag.load(std::memory_order_relaxed);
        const uint64_t zc    = g_play_start_stats.last_zc_skips.load(std::memory_order_relaxed);
        const uint64_t hit   = g_play_start_stats.last_load_hits.load(std::memory_order_relaxed);
        const uint64_t miss  = g_play_start_stats.last_load_misses.load(std::memory_order_relaxed);

        LARGE_INTEGER qf{}; QueryPerformanceFrequency(&qf);
        const double qpc_to_ms = (qf.QuadPart > 0) ? (1000.0 / static_cast<double>(qf.QuadPart)) : 0.0001;
        char modes_buf[512]{};
        size_t mpos = 0;
        const int interesting_modes[] = { 0, 1, 2, 8, 12, 14, 16, 29, 30 };
        for (int m : interesting_modes) {
            const uint64_t dqpc = g_stats.mode_qpc_ticks[m].load(std::memory_order_relaxed) - s0_mode_qpc[m];
            const uint64_t dpx  = g_stats.mode_pixels[m].load(std::memory_order_relaxed) - s0_mode_px[m];
            if (dqpc > 0 || dpx > 0) {
                mpos += static_cast<size_t>(std::snprintf(
                    modes_buf + mpos, sizeof(modes_buf) - mpos, " m%d=%.1fms(%.1fMpx)",
                    m, static_cast<double>(dqpc) * qpc_to_ms, static_cast<double>(dpx) / 1e6));
            }
        }

        int32_t gp_pw = 0, gp_ph = 0;
        uint64_t gp_pfnv = 0ULL;
        const bool gp_has_parity = g_gpu_playback.get_parity_dump_result(gp_pw, gp_ph, gp_pfnv);
        const double gp_sustain_fps = (sustain_ms > 0ULL) ? (static_cast<double>(sustain_frames) * 1000.0 / static_cast<double>(sustain_ms)) : 0.0;
        const double tl_emit_fps    = (sustain_ms > 0ULL) ? (static_cast<double>(sustain_emits) * 1000.0 / static_cast<double>(sustain_ms)) : 0.0;

        char gp_sess_buf[384]{};
        {
            const uint32_t raw_n = g_gpu_playback.stats.session_frame_count.load(std::memory_order_relaxed);
            const uint32_t n = std::min<uint32_t>(raw_n, GpuPlaybackTelemetry::kMaxSessionFrames);
            if (n > 0u) {
                std::vector<double> vt(n), vsc(n), vpl(n), vup(n), vdp(n);
                double sum_ms = 0.0;
                for (uint32_t i = 0u; i < n; ++i) {
                    vt[i]  = static_cast<double>(g_gpu_playback.stats.session_total_us[i]) / 1000.0;
                    vsc[i] = static_cast<double>(g_gpu_playback.stats.session_scene_us[i]) / 1000.0;
                    vpl[i] = static_cast<double>(g_gpu_playback.stats.session_plan_us[i]) / 1000.0;
                    vup[i] = static_cast<double>(g_gpu_playback.stats.session_upload_us[i]) / 1000.0;
                    vdp[i] = static_cast<double>(g_gpu_playback.stats.session_dispatch_us[i]) / 1000.0;
                    sum_ms += vt[i];
                }
                const double f0_ms = vt[0];
                auto pct = [](std::vector<double>& v, double p) -> double {
                    std::sort(v.begin(), v.end());
                    const size_t idx = static_cast<size_t>(p * static_cast<double>(v.size() - 1u));
                    return v[std::min(idx, v.size() - 1u)];
                };
                std::sort(vt.begin(), vt.end());
                auto pct_sorted = [](const std::vector<double>& s, double p) -> double {
                    const size_t idx = static_cast<size_t>(p * static_cast<double>(s.size() - 1u));
                    return s[std::min(idx, s.size() - 1u)];
                };
                const double p50 = pct_sorted(vt, 0.50);
                const double p90 = pct_sorted(vt, 0.90);
                const double p95 = pct_sorted(vt, 0.95);
                const double p99 = pct_sorted(vt, 0.99);
                const double mx  = vt.back();
                const double sc50 = pct(vsc, 0.50);
                const double pl50 = pct(vpl, 0.50);
                const double up50 = pct(vup, 0.50);
                const double dp50 = pct(vdp, 0.50);
                const double ufps = (sum_ms > 0.01) ? (static_cast<double>(n) * 1000.0 / sum_ms) : 0.0;
                std::snprintf(gp_sess_buf, sizeof(gp_sess_buf),
                    "e82_session: n=%u sum=%.2fms f0=%.2fms p50=%.2fms p90=%.2fms p95=%.2fms p99=%.2fms max=%.2fms stage_p50(sc=%.2f pl=%.2f up=%.2f dp=%.2f) uncapped_fps=%.1f\n",
                    n, sum_ms, f0_ms, p50, p90, p95, p99, mx, sc50, pl50, up50, dp50, ufps);
            }
        }

        std::snprintf(resp, resp_cap,
            "OK cold_play_bench name=%s live=%d ver=%s gen=%u\n"
            "timing: tot=%.2fms pre=%.2fms loop=%.2fms post=%.2fms ctrl=%.2fms frames=%llu clr=%d zc=%llu hit=%llu miss=%llu\n"
            "%s\n"
            "e82_gpu_play: frames=%llu fb=%llu sustain=%.2fs gp_fps=%.2f emit_fps=%.2f(emits=%llu) ttff=%.2fms last(tot=%.2f sc=%.2f pl=%.2f up=%.2f dp=%.2f) tiles(disp=%llu skip=%llu up=%llu) memo(pre=%llu fld=%llu) occ=%llu resamp=%llu reuse=%llu(m=0x%X) preplan=%llu/%llu surf=%llu vram=%.1fMB lod=%u ops=%u layers=%u/%u rej=0x%X fail=%u parity=%d(%dx%d fnv=%016llX)\n"
            "%s"
            "cache: hit=%llu miss=%llu ev=%llu ram_mb=%.1f | direct: tiles=%llu fb=%llu rej=0x%X\n"
            "pfor: calls=%llu items=%llu nest=%llu workers=%u | comp: tot=%llu byp=%llu\n"
            "modes_thread_ms:%s\n"
            "engines: mip=%llu(%.1fMpx) swap_z=%llu(%.1fMB) slab=%llu/%llu ttas=%llu/%llu vpn=%llu(%.1fMpx) vpb=%llu(%.1fMpx) bil=%llu(%.1fMpx) fill=%llu cmt=%llu cpy=%llu\n"
            "e81_bicubic: calls=%llu px=%.1fMpx(op=%.1fM tr=%.1fM mx=%.1fM) fb=%llu(mask=0x%X) last_src=%ux%u last_dst=%ux%u\n"
            "e81b_rect: calls=%llu mt=%llu(w=%u warm=%llu cold=%llu) px=%.1fMpx(op=%.1fM tr=%.1fM mx=%.1fM) fb=%llu(mask=0x%X) last_dst=%ux%u\n"
            "e81c_gpu: calls=%llu disp=%llu ring_hit=%llu vram_hit=%llu vram_up=%llu ev=%llu pool=%u/%u px=%.1fMpx fb=%llu fail=%u/0x%X dev=%s\n"
            "mem: priv_mb=%.1f limit_mb=%.1f csp_slab_mb=%.1f pressure=%d pause_slab=%d pause_comp=%d\n"
            "profile: samples=%llu path=%s\n",
            name ? name : "cold",
            g_live_enabled.load(std::memory_order_relaxed) ? 1 : 0,
            kTurboVersionStr, static_cast<unsigned>(g_my_generation),
            tot_ms, pre_ms, loop_ms, post_ms, ctrl_ms,
            static_cast<unsigned long long>(f), clr,
            static_cast<unsigned long long>(zc),
            static_cast<unsigned long long>(hit),
            static_cast<unsigned long long>(miss),
            g_cold_bench_dump_summary,
            static_cast<unsigned long long>(g_gpu_playback.stats.frames_rendered.load(std::memory_order_relaxed) - s0_gp_frames),
            static_cast<unsigned long long>(g_gpu_playback.stats.frames_fallback.load(std::memory_order_relaxed) - s0_gp_fb),
            static_cast<double>(sustain_ms) / 1000.0,
            gp_sustain_fps,
            tl_emit_fps,
            static_cast<unsigned long long>(g_stats.timeline_emit_frames.load(std::memory_order_relaxed) - s0_tl_emits),
            static_cast<double>(g_gpu_playback.stats.last_ttff_us.load(std::memory_order_relaxed)) / 1000.0,
            static_cast<double>(g_gpu_playback.stats.last_total_us.load(std::memory_order_relaxed)) / 1000.0,
            static_cast<double>(g_gpu_playback.stats.last_scene_us.load(std::memory_order_relaxed)) / 1000.0,
            static_cast<double>(g_gpu_playback.stats.last_plan_us.load(std::memory_order_relaxed)) / 1000.0,
            static_cast<double>(g_gpu_playback.stats.last_upload_us.load(std::memory_order_relaxed)) / 1000.0,
            static_cast<double>(g_gpu_playback.stats.last_dispatch_us.load(std::memory_order_relaxed)) / 1000.0,
            static_cast<unsigned long long>(g_gpu_playback.stats.tiles_dispatched.load(std::memory_order_relaxed) - s0_gp_disp),
            static_cast<unsigned long long>(g_gpu_playback.stats.tiles_skipped.load(std::memory_order_relaxed) - s0_gp_skip),
            static_cast<unsigned long long>(g_gpu_playback.stats.tiles_uploaded.load(std::memory_order_relaxed) - s0_gp_up),
            static_cast<unsigned long long>(g_gpu_playback.stats.prefix_memo_hits.load(std::memory_order_relaxed) - s0_gp_pre),
            static_cast<unsigned long long>(g_gpu_playback.stats.folder_memo_hits.load(std::memory_order_relaxed) - s0_gp_fld),
            static_cast<unsigned long long>(g_gpu_playback.stats.occluded_ops.load(std::memory_order_relaxed) - s0_gp_occ),
            static_cast<unsigned long long>(g_gpu_playback.stats.resample_jobs.load(std::memory_order_relaxed) - s0_gp_resamp),
            static_cast<unsigned long long>(g_gpu_playback.stats.same_frame_reuses.load(std::memory_order_relaxed) - s0_gp_reuse),
            g_gpu_playback.stats.reuse_miss_mask.load(std::memory_order_relaxed),
            static_cast<unsigned long long>(g_gpu_playback.stats.async_preplan_hits.load(std::memory_order_relaxed) - s0_gp_phit),
            static_cast<unsigned long long>(g_gpu_playback.stats.async_preplan_kicks.load(std::memory_order_relaxed) - s0_gp_pkick),
            static_cast<unsigned long long>(g_gpu_playback.stats.surface_cache_hits.load(std::memory_order_relaxed) - s0_gp_scache),
            static_cast<double>(g_gpu_playback.stats.vram_bytes.load(std::memory_order_relaxed)) / (1024.0 * 1024.0),
            g_gpu_playback.stats.last_lod.load(std::memory_order_relaxed),
            g_gpu_playback.stats.last_frame_ops.load(std::memory_order_relaxed),
            g_gpu_playback.stats.last_layers_visible.load(std::memory_order_relaxed),
            g_gpu_playback.stats.last_layers_total.load(std::memory_order_relaxed),
            g_gpu_playback.stats.last_reject_mask.load(std::memory_order_relaxed),
            g_gpu_playback.stats.init_fail_step.load(std::memory_order_relaxed),
            gp_has_parity ? 1 : 0, gp_pw, gp_ph, static_cast<unsigned long long>(gp_pfnv),
            gp_sess_buf,
            static_cast<unsigned long long>(g_stats.comp_cache_hits.load(std::memory_order_relaxed) - s0_c_hits),
            static_cast<unsigned long long>(g_stats.comp_cache_misses.load(std::memory_order_relaxed) - s0_c_miss),
            static_cast<unsigned long long>(g_stats.comp_cache_evictions.load(std::memory_order_relaxed) - s0_c_ev),
            static_cast<double>(g_comp_cache.bytes_used()) / (1024.0 * 1024.0),
            static_cast<unsigned long long>(g_stats.direct_render_tiles.load(std::memory_order_relaxed) - s0_dir_tiles),
            static_cast<unsigned long long>(g_stats.direct_render_fallbacks.load(std::memory_order_relaxed) - s0_dir_fb),
            static_cast<unsigned>(g_stats.direct_reject_mask.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_stats.parallel_for_calls.load(std::memory_order_relaxed) - s0_pfor_calls),
            static_cast<unsigned long long>(g_stats.parallel_for_items.load(std::memory_order_relaxed) - s0_pfor_items),
            static_cast<unsigned long long>(g_stats.parallel_for_nested_inline.load(std::memory_order_relaxed) - s0_pfor_nest),
            static_cast<unsigned>(g_fast_canvas_pool.worker_count()),
            static_cast<unsigned long long>(g_stats.total_calls.load(std::memory_order_relaxed) - s0_comp_tot),
            static_cast<unsigned long long>(g_stats.bypass_stock_calls.load(std::memory_order_relaxed) - s0_comp_byp),
            modes_buf,
            static_cast<unsigned long long>(g_mipmap_turbo.calls.load(std::memory_order_relaxed) - s0_mip_c),
            static_cast<double>(g_mipmap_turbo.out_pixels.load(std::memory_order_relaxed) - s0_mip_px) / 1e6,
            static_cast<unsigned long long>(g_swap_fast_zlib_calls.load(std::memory_order_relaxed) - s0_swap_c),
            static_cast<double>(g_swap_fast_zlib_raw_bytes.load(std::memory_order_relaxed) - s0_swap_b) / (1024.0 * 1024.0),
            static_cast<unsigned long long>(g_stats.slab_pool_hits.load(std::memory_order_relaxed) - s0_slab_h),
            static_cast<unsigned long long>(g_stats.slab_pool_misses.load(std::memory_order_relaxed) - s0_slab_m),
            static_cast<unsigned long long>(g_stats.spinlock_fast_spins.load(std::memory_order_relaxed) - s0_ttas_sp),
            static_cast<unsigned long long>(g_stats.spinlock_yield_fallbacks.load(std::memory_order_relaxed) - s0_ttas_yld),
            static_cast<unsigned long long>(g_stats.viewport_nearest_calls.load(std::memory_order_relaxed) - s0_vpn_c),
            static_cast<double>(g_stats.viewport_nearest_pixels.load(std::memory_order_relaxed) - s0_vpn_px) / 1e6,
            static_cast<unsigned long long>(g_vp_bilinear_scanline.calls() - s0_vpb_c),
            static_cast<double>(g_vp_bilinear_scanline.pixels() - s0_vpb_px) / 1e6,
            static_cast<unsigned long long>(g_stats.bilinear_resample_calls.load(std::memory_order_relaxed) - s0_bil_c),
            static_cast<double>(g_stats.bilinear_resample_pixels.load(std::memory_order_relaxed) - s0_bil_px) / 1e6,
            static_cast<unsigned long long>(g_stats.tile_fill_avx2_calls.load(std::memory_order_relaxed) - s0_fill_c),
            static_cast<unsigned long long>(g_stats.composite_rect_mt_calls.load(std::memory_order_relaxed) - s0_comp_mt_c),
            static_cast<unsigned long long>(g_stats.copy_rect_mt_calls.load(std::memory_order_relaxed) - s0_copy_mt_c),
            static_cast<unsigned long long>(g_bicubic_resample.calls.load(std::memory_order_relaxed) - s0_bic_c),
            static_cast<double>(g_bicubic_resample.pixels.load(std::memory_order_relaxed) - s0_bic_px) / 1e6,
            static_cast<double>(g_bicubic_resample.opaque_px.load(std::memory_order_relaxed) - s0_bic_op) / 1e6,
            static_cast<double>(g_bicubic_resample.trans_px.load(std::memory_order_relaxed) - s0_bic_tr) / 1e6,
            static_cast<double>(g_bicubic_resample.mixed_px.load(std::memory_order_relaxed) - s0_bic_mx) / 1e6,
            static_cast<unsigned long long>(g_bicubic_resample.fallbacks.load(std::memory_order_relaxed) - s0_bic_fb),
            static_cast<unsigned>(g_bicubic_resample.fb_mask.load(std::memory_order_relaxed)),
            static_cast<unsigned>(g_bicubic_resample.last_src_wh.load(std::memory_order_relaxed) >> 16),
            static_cast<unsigned>(g_bicubic_resample.last_src_wh.load(std::memory_order_relaxed) & 0xFFFFu),
            static_cast<unsigned>(g_bicubic_resample.last_dst_wh.load(std::memory_order_relaxed) >> 16),
            static_cast<unsigned>(g_bicubic_resample.last_dst_wh.load(std::memory_order_relaxed) & 0xFFFFu),
            static_cast<unsigned long long>(g_resample_rect.calls.load(std::memory_order_relaxed) - s0_rr_c),
            static_cast<unsigned long long>(g_resample_rect.mt_dispatches.load(std::memory_order_relaxed) - s0_rr_mt),
            static_cast<unsigned>(g_resample_pool.worker_count()),
            static_cast<unsigned long long>(g_resample_pool.warm_wakes() - s0_rp_warm),
            static_cast<unsigned long long>(g_resample_pool.cold_wakes() - s0_rp_cold),
            static_cast<double>(g_resample_rect.pixels.load(std::memory_order_relaxed) - s0_rr_px) / 1e6,
            static_cast<double>(g_resample_rect.opaque_px.load(std::memory_order_relaxed) - s0_rr_op) / 1e6,
            static_cast<double>(g_resample_rect.trans_px.load(std::memory_order_relaxed) - s0_rr_tr) / 1e6,
            static_cast<double>(g_resample_rect.mixed_px.load(std::memory_order_relaxed) - s0_rr_mx) / 1e6,
            static_cast<unsigned long long>(g_resample_rect.fallbacks.load(std::memory_order_relaxed) - s0_rr_fb),
            static_cast<unsigned>(g_resample_rect.fb_mask.load(std::memory_order_relaxed)),
            static_cast<unsigned>(g_resample_rect.last_dst_wh.load(std::memory_order_relaxed) >> 16),
            static_cast<unsigned>(g_resample_rect.last_dst_wh.load(std::memory_order_relaxed) & 0xFFFFu),
            static_cast<unsigned long long>(g_gpu_bicubic.calls_handled.load(std::memory_order_relaxed) - s0_gpu_c),
            static_cast<unsigned long long>(g_gpu_bicubic.gpu_dispatches.load(std::memory_order_relaxed) - s0_gpu_disp),
            static_cast<unsigned long long>(g_gpu_bicubic.ring_hits.load(std::memory_order_relaxed) - s0_gpu_rhit),
            static_cast<unsigned long long>(g_gpu_bicubic.tile_vram_hits.load(std::memory_order_relaxed) - s0_gpu_vhit),
            static_cast<unsigned long long>(g_gpu_bicubic.tile_vram_uploads.load(std::memory_order_relaxed) - s0_gpu_vup),
            static_cast<unsigned long long>(g_gpu_bicubic.tile_vram_evictions.load(std::memory_order_relaxed) - s0_gpu_vev),
            static_cast<unsigned>(g_gpu_bicubic.active_pool_used.load(std::memory_order_relaxed)),
            static_cast<unsigned>(g_gpu_bicubic.active_pool_slots.load(std::memory_order_relaxed)),
            static_cast<double>(g_gpu_bicubic.pixels_served.load(std::memory_order_relaxed) - s0_gpu_px) / 1e6,
            static_cast<unsigned long long>(g_gpu_bicubic.fallbacks.load(std::memory_order_relaxed) - s0_gpu_fb),
            static_cast<unsigned>(g_gpu_bicubic.init_fail_step.load(std::memory_order_relaxed)),
            static_cast<unsigned>(g_gpu_bicubic.init_fail_hr.load(std::memory_order_relaxed)),
            g_gpu_bicubic.adapter_name()[0] ? g_gpu_bicubic.adapter_name() : "(uninit)",
            static_cast<double>(g_mem_pressure.last_priv_usage()) / (1024.0 * 1024.0),
            static_cast<double>(g_mem_pressure.last_mem_limit()) / (1024.0 * 1024.0),
            static_cast<double>(g_mem_pressure.last_csp_slab_bytes()) / (1024.0 * 1024.0),
            g_mem_pressure.under_pressure() ? 1 : 0,
            g_mem_pressure.pause_slab_pool() ? 1 : 0,
            g_mem_pressure.pause_comp_cache() ? 1 : 0,
            static_cast<unsigned long long>(pctx.samples),
            prof_u8[0] ? prof_u8 : "(none)"
        );
    };
    return cb;
}

static void initialize_once() {
    bool expected = false;
    if (!g_initialized.compare_exchange_strong(expected, true)) return;

    HMODULE self_pin = nullptr;
    GetModuleHandleExW(
        GET_MODULE_HANDLE_EX_FLAG_PIN | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
        reinterpret_cast<LPCWSTR>(&initialize_once),
        &self_pin
    );

    // Kill switch: if a DISABLED file exists next to the DLL or in %LOCALAPPDATA%\CSP-Turbo, run stock CSP.
    if (GetFileAttributesW(paths::kill_switch_path()) != INVALID_FILE_ATTRIBUTES ||
        GetFileAttributesW(paths::data_kill_switch_path()) != INVALID_FILE_ATTRIBUTES) {
        log_init("[CSP-Turbo] DISABLED file detected; running Clip Studio Paint stock.");
        return;
    }

    g_cfg     = load_config(resolve_ini_path());
    g_cfg_ext = load_config_ext(resolve_ini_path());
    g_cfg.feature_turbo_prefs_ui = false;
    g_cfg.toggle_vk              = 0;
#ifdef CSP_TURBO_SINGLE_DLL
    g_cfg.auto_hot_reload        = false;
#endif
    g_live_enabled.store(g_cfg.enabled, std::memory_order_release);
    g_stats.live_enabled.store(g_cfg.enabled, std::memory_order_relaxed);

    if (!VersionAndTraceManager::begin_session(
            kTurboVersionStr, 0u, resolve_ini_path(),
            g_cfg.verify_host_sha256, false, &log_init)) {
        return;
    }
    InlineHookX64::set_trace_callbacks(
        &VersionAndTraceManager::on_before_hook_install,
        &VersionAndTraceManager::on_hook_install_result
    );

    init_turbo_luts();
    boost_csp_process_priority_if_normal();
    // Lazy pool discipline: g_pfor_pool is superseded by g_fast_canvas_pool (0 zombie threads!),
    // while g_pool and g_resample_pool initialize lazily on first use (saves ~23 idle threads at startup!).
    g_fast_canvas_pool.init(g_cfg.parallel_for_threads);
    fg_timer_refresh_throttled(true);

    HMODULE hMain = GetModuleHandleW(nullptr);
    if (!hMain) {
        log_init("[CSP-Turbo v3.5.6] GetModuleHandleW(nullptr) failed.");
        return;
    }
    auto* base = reinterpret_cast<uint8_t*>(hMain);
    g_exe_base = reinterpret_cast<uint64_t>(hMain);

    // Allocate permanent 16 KiB indirect hook trampoline pool for zero-restart Live Hot-Reload!
    if (!g_hot_pool_storage.init()) {
        log_init("[CSP-Turbo v3.5.6] IndirectHookPool init failed; running direct hooks.");
        g_hot_pool = nullptr;
    } else {
        g_hot_pool = &g_hot_pool_storage;
    }

#ifndef CSP_TURBO_SINGLE_DLL
    // Record current on-disk core DLL SHA-256 so auto-watch only reloads future builds
    uint64_t boot_sz = 0;
    hot_reload_sec::hash_file_only(hot_reload_sec::core_src_path(), &boot_sz, g_loaded_core_sha256);
#endif

    g_ui_cache.init(base);
    g_sqlite_turbo.init(base);
    g_dyncast_cache.init(base);
    g_gdi_text_cache.init(base);
    g_gdi_measure_cache.init(base);
    g_win_pt_cache.init();
    g_drag_coalescer.init();
    g_comp_cache.init(base, g_cfg.composite_cache_mb);
    g_schema_fast_skip.init(base);
    g_slab_pool.set_budget_mb(g_cfg.tile_slab_pool_mb);
    {
        uint64_t sm_rva = g_sym_table.global_rva("SwapManager::Global");
        if (sm_rva == 0ULL && !g_sym_table.map_loaded()) sm_rva = CspMemPressureMonitor::kRvaSwapMgrSingleton;
        g_mem_pressure.init(base, sm_rva);
        g_swap_io_coalesce.init(
            base,
            g_sym_table.helper_fn<SwapViewReadFn>("SwapView::Read"),
            g_sym_table.helper_fn<SwapViewWriteFn>("SwapView::Write")
        );
        enforce_mem_pressure(true);
    }
    g_viewport_nearest.init(base);
    g_fn_tb_unlock = g_sym_table.helper_fn<void(__fastcall*)(void*)>("TileHandle::Unlock");
    g_fn_rw_unlock = g_sym_table.helper_fn<void(__fastcall*)(void*)>("ScopedLock::Unlock");
    g_auto_tool.init(base, &g_orig_select_subtool, paths::rules_primary_path(), paths::rules_fallback_path());
    AutoToolSwitcher::s_diag_log_fn = &log_init;
    g_file_history.init(base, g_cfg, &g_stats);
    g_features_panel.init(base, &g_auto_tool, &g_file_history, &commit_prefs_from_ui, &g_cfg);
    g_features_panel.set_hot_reload_callback(&request_hot_reload_from_ui);
    TurboFeaturesPanel::set_redo_recovery_hooks(&on_ui_redo_recover, &on_ui_redo_status);
    TurboFeaturesPanel::set_temp_loop_hooks(&on_ui_temp_loop_toggle, &on_ui_temp_loop_status);
    TurboFeaturesPanel::set_cmdbar_groups_hooks(&on_ui_cmdbar_open_menu, &on_ui_cmdbar_status);
    TurboFeaturesPanel::set_brush_size_lock_hooks(&on_ui_brush_lock_toggle, &on_ui_brush_lock_unlock_all, &on_ui_brush_lock_status);
    TurboFeaturesPanel::set_refresh_canvas_hook(&trigger_canvas_render_refresh);
    TurboFeaturesPanel::set_expanded_actions_hooks(
        &on_ui_exp_actions_studio, &on_ui_exp_actions_record, &on_ui_exp_actions_run, &on_ui_exp_actions_status);
    TurboFeaturesPanel::set_expanded_actions_my_list_hook(&on_ui_exp_actions_my_list);
    {
        const auto cbs = make_expanded_action_custom_cbs();
        g_expanded_actions.init(base, &g_orig_select_subtool, &cbs);
        g_expanded_actions.set_toast_enabled(g_cfg_ext.expanded_actions_toast);
    }
    g_smooth_viewport.init(base, g_inv_coalescer.paint_epoch_ptr());
    g_canvas_mt.init(base);
    g_screen_blit_mt.init(base);
    g_d3d11_presenter.init(base);
    g_playback_scrub.init(base);
    g_playback_scrub.bind_temp_loop_query(&query_temp_loop_for_scrub);
    g_playback_scrub.bind_timeline_exclude_rect(&query_timeline_layout_rect_for_scrub);
    g_redo_recovery.init(base);
    g_redo_recovery.bind_live_ext_ptr(&g_cfg_ext);
    g_redo_recovery.bind_active_model_query(&query_live_active_canvas_model_for_redo_seh);
    g_temp_loop.init(base, &g_playback_scrub);
    g_temp_loop.bind_active_canvas_query(&query_live_active_canvas_model_for_redo_seh);
    init_timeline_gpu(base);
    g_cmdbar_groups.init(base);
    g_cmdbar_groups.bind_callbacks(&on_cmdbar_hud_toast, &on_cmdbar_chime, nullptr);
    g_brush_size_lock.init(base);
    g_vertical_panel_dock.init(reinterpret_cast<uintptr_t>(base), paths::data_dir());
    g_vertical_panel_dock.set_min_pane_width(g_cfg_ext.vertical_panel_dock_min_width);
    g_layer_select_popup.init(base);
    create_ui_panel_msg_hwnd();
    g_prefs_ui.init(base, &g_auto_tool, &g_file_history, &commit_prefs_from_ui, &open_features_panel_from_prefs);
    g_extchunk_cache.init(base);
    g_offscreen_scan.init(base);
    g_area_resample.init(base);
    g_bilinear_resample.init(base);
    g_bicubic_resample.init(base);
    g_resample_rect.init(base);
    g_gpu_bicubic.configure(g_cfg_ext.gpu_resample_adapter_idx, g_cfg_ext.gpu_resample_vram_mb);
    g_gpu_playback.set_materialize_ctx_hooks(gp::MatCtxHooks{ &e82_mat_ctx_enter, &e82_mat_ctx_leave }, &e82_sandbox_log);
    g_gpu_playback.set_window_invalidate_fn(&e82_invalidate_main_window);
    g_gpu_playback.init(&g_gpu_bicubic.epoch_table);
    g_gpu_playback.configure(
        g_cfg.enabled && g_cfg_ext.exp_gpu_playback,
        g_cfg_ext.gpu_playback_vram_mb,
        g_cfg_ext.gpu_playback_first_frame_ms,
        g_d3d11_presenter,
        g_cfg_ext.gpu_playback_feature_mask,
        g_cfg_ext.gpu_playback_lut_vram_mb,
        g_cfg_ext.gpu_playback_mat_budget_ms
    );
    g_macro_3d.init(base);
    g_render3d_cache.init(base, 512u);
    g_smart_fill.init(base);
    g_smart_fill.on_settings_changed(
        g_cfg.enabled && g_cfg.feature_smart_fill && g_cfg_ext.exp_smart_fill_retro_unfill,
        g_cfg_ext.smart_fill_gap_suggestions != 0u
    );
    g_brush_merge_turbo.init(base);
    g_mipmap_turbo.init(base);
    g_tl_ui_turbo.init(base);
    g_cel_label_cache.init(base);
    g_vp_bilinear_scanline.init(base);
    g_vp_areabox_scanline.init(base);
    g_vp_areabox_downscale.init(base);
    g_wt_prox_guard.init(base, rb_now_us());
    g_fn_show_window_tail = g_sym_table.helper_fn<ShowWindowTailFn>("ShowWindowInner::Tail");
    g_fn_lock_seek        = g_sym_table.helper_fn<LockSeekFn>("TileAcc::Seek");

    // Engine 31b: Launch async startup prefetcher immediately (~14% into OnStart)
    // to warm OS page cache for remaining PlugIn/CFPI modules & SQLite DBs in parallel!
    if (g_cfg.enabled && g_cfg.accel_startup_prefetch) {
        StartupIOPrefetcher::launch_async(&g_stats, g_cfg.enable_stats);
    }

    const int active = install_all_hooks(hMain, base, false);
    VersionAndTraceManager::finish_hook_session_summary(active);
    g_active_gen_cb = make_this_gen_callbacks();
    g_applied_ui_live_state   = g_live_enabled.load(std::memory_order_acquire);
    g_applied_ui_toggle_count = g_stats.toggle_count.load(std::memory_order_acquire);

    // Register normal-exit hook (runs BEFORE ExitProcess terminates worker threads / takes Loader Lock!)
    std::atexit(&on_process_atexit);

    g_active_engines_count = active;
    char msg[448]{};
    std::snprintf(msg, sizeof(msg),
                  "[CSP-Turbo v%s] Initialized cleanly (%d engines/features active, %zu indirect inline + %zu IAT hot-reload slots: Live Hot-Reload + Orbital Mouse-Pivot Rotate + Smooth Zoom v3 + CSP-Matched Panel Icon).",
                  kTurboVersionStr, active,
                  g_hot_pool ? g_hot_pool->inline_count() : 0u,
                  g_hot_pool ? g_hot_pool->iat_count() : 0u);
    log_init(msg);

#ifdef CSP_TURBO_SINGLE_DLL
    g_flusher_thread = CreateThread(nullptr, 256u * 1024u, stats_flusher_proc, nullptr, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
#else
    g_profiler.set_recorder_enabled(g_cfg.profile_ring_enabled);
    g_profiler.set_auto_write_enabled(g_cfg.profile_auto_write);
    g_profiler.set_auto_write_config(paths::live_profile_path(), g_exe_base, g_cfg.profile_duration_sec, &g_stats.auto_profile_flushes);
    g_profiler.set_recorder_interval_ms(g_cfg.profile_ring_interval_ms);
    g_recorder_thread = CreateThread(nullptr, 256u * 1024u, flight_recorder_proc, nullptr, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
    g_flusher_thread  = CreateThread(nullptr, 256u * 1024u, stats_flusher_proc, nullptr, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
    g_autobench.start(make_autobench_callbacks());
#endif
}

// v3.7.0 Hybrid Self-Healing Address Library hook installers:
// Resolve target RVA + expected prologue from g_sym_table (loaded from profiles/csp_<sha8>.map
// + runtime PE/RTTI resolvers). When a symbol map is loaded, NEVER fall back to stale hardcoded
// RVAs — a missing symbol cleanly skips ONLY that hook/engine!
static bool install_sym_hook(
    InlineHookX64& hook,
    uint8_t*       base,
    const char*    sym_name,
    void*          detour,
    uint64_t       fallback_rva,
    const uint8_t* fallback_pro,
    size_t         fallback_len
) noexcept {
    if (g_sym_table.map_loaded()) {
        const auto* e = g_sym_table.find_hook(sym_name);
        if (!e || e->rva == 0 || e->prologue_len < 5) return false;
        return hook.install(base + e->rva, detour, e->prologue, e->prologue_len);
    }
    if (fallback_rva == 0) return false;
    return hook.install(base + fallback_rva, detour, fallback_pro, fallback_len);
}

static bool install_sym_hook_rip(
    InlineHookX64& hook,
    uint8_t*       base,
    const char*    sym_name,
    void*          detour,
    size_t         rip_disp_offset,
    uint64_t       fallback_rva,
    const uint8_t* fallback_pro,
    size_t         fallback_len
) noexcept {
    if (g_sym_table.map_loaded()) {
        const auto* e = g_sym_table.find_hook(sym_name);
        if (!e || e->rva == 0 || e->prologue_len < 5) return false;
        return hook.install_reloc_rip_mov_rax(base + e->rva, detour, e->prologue, e->prologue_len, rip_disp_offset);
    }
    if (fallback_rva == 0) return false;
    return hook.install_reloc_rip_mov_rax(base + fallback_rva, detour, fallback_pro, fallback_len, rip_disp_offset);
}

static int install_all_hooks(HMODULE hMain, uint8_t* base, bool is_hot_reload) {
    if (g_hot_pool) {
        InlineHookX64::set_hot_reload_pool(g_hot_pool, g_my_generation);
    }
    // Batch-pack all ~166 hook trampolines into ~4 contiguous 4 KiB W^X pages inside one 64 KiB VA slab!
    InlineHookX64::begin_trampoline_batch();
    struct TrampBatchGuard {
        bool active = true;
        void commit() noexcept {
            if (active) {
                active = false;
                InlineHookX64::end_trampoline_batch();
            }
        }
        ~TrampBatchGuard() noexcept { commit(); }
    } tramp_batch_guard;

    int active = 0;

    // Engine 1: PWBlockRender::Render
    if (install_sym_hook(g_block_render_hook, base, "PWBlockRender::Render", reinterpret_cast<void*>(&detour_pw_block_render), kRvaPWBlockRender, kPrologueBlockRender, sizeof(kPrologueBlockRender))) {
        g_orig_block_render = reinterpret_cast<PWBlockRenderFn>(g_block_render_hook.trampoline());
        ++active;
    }

    // Engine 2: SwapCompressor (LZ4T decode passthrough always ready)
    {
        const bool ok_c = install_sym_hook(g_swap_compress_hook, base, "PWZLibSwapCompressor::Compress", reinterpret_cast<void*>(&detour_swap_compress), kRvaSwapCompress, kPrologueSwapCompress, sizeof(kPrologueSwapCompress));
        const bool ok_d = install_sym_hook(g_swap_decompress_hook, base, "PWZLibSwapCompressor::Decompress", reinterpret_cast<void*>(&detour_swap_decompress), kRvaSwapDecompress, kPrologueSwapDecompress, sizeof(kPrologueSwapDecompress));
        if (ok_c && ok_d) {
            g_orig_swap_compress   = reinterpret_cast<SwapCompressFn>(g_swap_compress_hook.trampoline());
            g_orig_swap_decompress = reinterpret_cast<SwapDecompressFn>(g_swap_decompress_hook.trampoline());
            ++active;
        }
    }

    // Engine 3: Timeline 1ms timer (v3.7.2: adds PWTimeLinePlayer::StopThread @ 0x30EFD00 for clean Stop/Pause timer release)
    {
        const bool ok_s  = install_sym_hook(g_timeline_start_hook, base, "PWTimeLinePlayer::Start", reinterpret_cast<void*>(&detour_timeline_start), kRvaTimelineStart, kPrologueTimelineStart, sizeof(kPrologueTimelineStart));
        const bool ok_dt = install_sym_hook(g_timeline_dtor_hook, base, "PWTimeLinePlayer::dtor", reinterpret_cast<void*>(&detour_timeline_dtor), kRvaTimelineDtor, kPrologueTimelineDtor, sizeof(kPrologueTimelineDtor));
        const bool ok_st = install_sym_hook(g_timeline_stop_thread_hook, base, "PWTimeLinePlayer::StopThread", reinterpret_cast<void*>(&detour_timeline_stop_thread), kRvaTimelineStopThread, kPrologueTimelineStopThread, sizeof(kPrologueTimelineStopThread));
        const bool ok_ts = install_sym_hook(g_timer_start_hook, base, "PWTimer::StartImpl", reinterpret_cast<void*>(&detour_timer_start_impl), kRvaTimerStartImpl, kPrologueTimerStartImpl, sizeof(kPrologueTimerStartImpl));
        const bool ok_tp = install_sym_hook(g_timer_stop_hook, base, "PWTimer::Stop", reinterpret_cast<void*>(&detour_timer_stop), kRvaTimerStop, kPrologueTimerStop, sizeof(kPrologueTimerStop));
        if (ok_st) g_orig_timeline_stop_thread = reinterpret_cast<TimelineStopThreadFn>(g_timeline_stop_thread_hook.trampoline());
        if (ok_s && ok_dt && ok_ts && ok_tp) {
            g_orig_timeline_start = reinterpret_cast<TimelineStartFn>(g_timeline_start_hook.trampoline());
            g_orig_timeline_dtor  = reinterpret_cast<TimelineDtorFn>(g_timeline_dtor_hook.trampoline());
            g_orig_timer_start    = reinterpret_cast<TimerStartImplFn>(g_timer_start_hook.trampoline());
            g_orig_timer_stop     = reinterpret_cast<TimerStopFn>(g_timer_stop_hook.trampoline());
            ++active;
            log_init("[CSP-Turbo v3.7.2] Engine 3 ACTIVE: Timeline 1ms Precision Timer + StopThread Release Guard.");
        }
    }

    // Engine 4: UXD2DBitmapCache (v3.7.2: CSP 5.2.1.0 @ 0x4784AE0 / 0x4783DE0 + make_shared dispose slot 0x51011F0)
    if (g_sym_table.require_engine("Engine 4 (UXD2DBitmapCache)",
            {"UXSurface::Draw", "UXSurface::Dtor"},
            {"UXBitmap::Width", "UXBitmap::Height", "UXBitmap::Pitch", "UXBitmap::Pixels", "UXSurface::MakeSharedDispose"},
            {"UXSurface::DisposeSlot"}, {}, {},
            is_hot_reload ? nullptr : &log_init))
    {
        const bool ok_dr = install_sym_hook(g_ux_draw_hook, base, "UXSurface::Draw", reinterpret_cast<void*>(&detour_ux_surface_draw), kRvaUXSurfaceDraw, kPrologueUXSurfaceDraw, sizeof(kPrologueUXSurfaceDraw));
        const bool ok_dt = install_sym_hook(g_ux_dtor_hook, base, "UXSurface::Dtor", reinterpret_cast<void*>(&detour_ux_surface_dtor), kRvaUXSurfaceDtor, kPrologueUXSurfaceDtor, sizeof(kPrologueUXSurfaceDtor));
        if (ok_dr && ok_dt) {
            g_orig_ux_draw = reinterpret_cast<UXDrawFn>(g_ux_draw_hook.trampoline());
            g_orig_ux_dtor = reinterpret_cast<UXDtorFn>(g_ux_dtor_hook.trampoline());
            g_orig_ux_ms_dispose = g_sym_table.helper_fn<UxMsDisposeFn>("UXSurface::MakeSharedDispose");
            void** slot = g_sym_table.global_ptr<void*>("UXSurface::DisposeSlot");
            if (slot && g_orig_ux_ms_dispose &&
                patch_ux_ms_dispose_slot(slot, reinterpret_cast<void*>(&detour_ux_ms_dispose))) {
                g_ux_ms_dispose_slot = slot;
            }
            ++active;
            log_init("[CSP-Turbo v3.7.2] Engine 4 ACTIVE: UXD2DBitmapCache + MakeShared Dispose Guard + DPI-Aware Cache.");
        } else {
            if (ok_dr) g_ux_draw_hook.uninstall();
            if (ok_dt) g_ux_dtor_hook.uninstall();
            log_init("[CSP-Turbo v3.7.2] Engine 4 SKIPPED: prologue mismatch.");
        }
    }

    // Engine 5: SQLiteTurbo
    if (install_sym_hook(g_sqlite_open_hook, base, "sqlite3_open_v2", reinterpret_cast<void*>(&detour_sqlite_open_v2), kRvaSqliteOpenV2, kPrologueSqliteOpenV2, sizeof(kPrologueSqliteOpenV2))) {
        g_orig_sqlite_open = reinterpret_cast<SqliteOpenV2Fn>(g_sqlite_open_hook.trampoline());
        ++active;
    }

    // Engine 9: RTDynamicCast Vtable Cache (CSP 5.2.1.0 @ 0x114A540, atomic helper/global gate)
    if (g_sym_table.require_engine("Engine 9 (RTDynamicCast Cache)",
            {"RTDynamicCastNotifyLoop"},
            {"CRT::RTDynamicCast", "NotifyItem::GetId", "NotifyItem::NotifyOne"},
            {"RTTI::NotifySrcType", "RTTI::NotifyDstType"}, {}, {},
            is_hot_reload ? nullptr : &log_init) &&
        install_sym_hook(g_dyncast_loop_hook, base, "RTDynamicCastNotifyLoop", reinterpret_cast<void*>(&detour_dyncast_notify_loop),
                         kRvaDynCastNotifyLoop, kPrologueDynCastNotifyLoop, sizeof(kPrologueDynCastNotifyLoop))) {
        g_orig_dyncast_loop = reinterpret_cast<NotifyLoopFn>(g_dyncast_loop_hook.trampoline());
        ++active;
        log_init("[CSP-Turbo v3.7.1] Engine 9 ACTIVE: RTDynamicCast Vtable Cache + O(1) ID Index.");
    } else {
        log_init("[CSP-Turbo v3.7.1] Engine 9 SKIPPED: prologue/symbol mismatch.");
    }

    // Engine 10: AVX2/SSE4.1 4px Viewport Bilinear Resampler (0x143424790)
    if (install_sym_hook(g_bilinear_4px_hook, base, "ViewportBilinear4Px", reinterpret_cast<void*>(&detour_viewport_bilinear_4px), kRvaViewportBilinear4Px, kPrologueViewportBilinear4Px, sizeof(kPrologueViewportBilinear4Px))) {
        g_orig_bilinear_4px = reinterpret_cast<Bilinear4PxFn>(g_bilinear_4px_hook.trampoline());
        ++active;
        log_init("[CSP-Turbo v2.2] Engine 10 ACTIVE: AVX2/SSE4.1 4px Viewport Bilinear Resampler (0x143424790).");
    } else {
        log_init("[CSP-Turbo v2.2] Engine 10 SKIPPED: prologue mismatch.");
    }

    // Engine 47 (v3.5.7): AVX2/SSE4.1 4px Zoomed-Out Area-Box Viewport Resampler (0x143425180)
    if (install_sym_hook(g_viewport_area_box_4px_hook, base, "ViewportAreaBox4Px", reinterpret_cast<void*>(&detour_viewport_area_box_4px), kRvaViewportAreaBox4Px, kPrologueViewportAreaBox4Px, sizeof(kPrologueViewportAreaBox4Px))) {
        g_orig_viewport_area_box_4px = reinterpret_cast<ViewportAreaBox4PxFn>(g_viewport_area_box_4px_hook.trampoline());
        ++active;
        log_init("[CSP-Turbo v3.5.7] Engine 47 ACTIVE: Zero-Spill AVX2/SSE4.1 4px Area-Box Viewport Resampler (0x143425180).");
    } else {
        log_init("[CSP-Turbo v3.5.7] Engine 47 SKIPPED: prologue mismatch.");
    }

    // Engine 11: Persistent GDI Scratch DC/DIB + 2048-Entry LRU Text Cache (0x141B69C59)
    if (install_sym_hook(g_gdi_text_hook, base, "GDITextRenderInner", reinterpret_cast<void*>(&detour_gdi_text_render), kRvaGDITextRenderInner, kPrologueGDITextRenderInner, sizeof(kPrologueGDITextRenderInner))) {
        g_orig_gdi_text = reinterpret_cast<GDITextRenderFn>(g_gdi_text_hook.trampoline());
        ++active;
        log_init("[CSP-Turbo v2.3] Engine 11 ACTIVE: Persistent GDI Scratch DC/DIB + 2048-Entry LRU Text Cache (0x141B69C59).");
    } else {
        log_init("[CSP-Turbo v2.3] Engine 11 SKIPPED: prologue mismatch.");
    }

    // Engine 11b: Persistent GDI memDC + 2048-Entry LRU Text Measure Cache (0x141B6A1F0)
    if (install_sym_hook_rip(g_gdi_measure_hook, base, "GDITextMeasure", reinterpret_cast<void*>(&detour_gdi_text_measure), 13, kRvaGDITextMeasure, kPrologueGDITextMeasure, sizeof(kPrologueGDITextMeasure))) {
        g_orig_gdi_measure = reinterpret_cast<GDITextMeasureFn>(g_gdi_measure_hook.trampoline());
        ++active;
        log_init("[CSP-Turbo v2.3] Engine 11b ACTIVE: Persistent GDI memDC + 2048-Entry LRU Text Measure Cache (0x141B6A1F0).");
    } else {
        log_init("[CSP-Turbo v2.3] Engine 11b SKIPPED: prologue mismatch.");
    }

    // Engine 12: Redundant ShowWindow Guard + WindowFromPoint 2ms Spatial Cache
    {
        const bool ok_sw = install_sym_hook(g_show_window_hook, base, "ShowWindowInner", reinterpret_cast<void*>(&detour_show_window_inner), kRvaShowWindowInner, kPrologueShowWindowInner, sizeof(kPrologueShowWindowInner));
        const bool ok_wp = install_sym_hook(g_win_from_pt_hook, base, "WindowFromPoint", reinterpret_cast<void*>(&detour_window_from_point), kRvaWindowFromPoint, kPrologueWindowFromPoint, sizeof(kPrologueWindowFromPoint));
        if (ok_sw) g_orig_show_window = reinterpret_cast<ShowWindowInnerFn>(g_show_window_hook.trampoline());
        if (ok_wp) g_orig_win_from_pt = reinterpret_cast<WinFromPtFn>(g_win_from_pt_hook.trampoline());
        if (ok_sw && ok_wp) {
            ++active;
            log_init("[CSP-Turbo v2.3] Engine 12 ACTIVE: Redundant ShowWindow Guard + WindowFromPoint 2ms Cache.");
        } else {
            log_init("[CSP-Turbo v2.3] Engine 12 PARTIAL/SKIPPED: prologue mismatch.");
        }
        // Engine 12b: Self-verifying USER32!SetClassLongPtrW IAT Guard via Permanent Indirect IAT Pool
        void* orig_sclp = nullptr;
        if (g_hot_pool && g_hot_pool->register_or_swap_iat(
                hMain, "USER32.dll", "SetClassLongPtrW",
                reinterpret_cast<void*>(&iat_SetClassLongPtrW), g_my_generation, &orig_sclp)) {
            g_orig_SetClassLongPtrW = reinterpret_cast<SetClassLongPtrWFn>(orig_sclp);
            g_temp_loop.bind_raw_set_class_long_ptr(g_orig_SetClassLongPtrW);
            g_cmdbar_groups.bind_callbacks(&on_cmdbar_hud_toast, &on_cmdbar_chime, g_orig_SetClassLongPtrW);
            g_brush_size_lock.bind_raw_set_class_long_ptr(g_orig_SetClassLongPtrW);
            g_vertical_panel_dock.bind_raw_set_class_long_ptr(g_orig_SetClassLongPtrW);
            if (!is_hot_reload) {
                log_init("[CSP-Turbo v3.5.6] Engine 12b ACTIVE: SetClassLongPtrW(GCLP_HCURSOR) Indirect IAT Guard.");
            }
        }
        // Engine 12c (v3.7.2): Redundant USER32!SetCursor Indirect IAT Guard (12.1% of UI wait samples!)
        void* orig_scur = nullptr;
        if (g_hot_pool && g_hot_pool->register_or_swap_iat(
                hMain, "USER32.dll", "SetCursor",
                reinterpret_cast<void*>(&iat_SetCursor), g_my_generation, &orig_scur)) {
            g_orig_SetCursor = reinterpret_cast<SetCursorFn>(orig_scur);
            ++active;
            log_init("[CSP-Turbo v3.7.2] Engine 12c ACTIVE: USER32!SetCursor Redundant-Syscall Guard.");
        }
    }

    // Engine 13: Zero-Atomic Pointer-Only IsDescendantLayer DFS (atomic struct gate)
    if (g_sym_table.require_engine("Engine 13 (IsDescendantLayer)",
            {"IsDescendantLayer"}, {}, {},
            {"PWLayer.parent_px", "PWLayer.parent_ctrl", "PWLayer.children_beg", "PWLayer.children_end"}, {},
            is_hot_reload ? nullptr : &log_init) &&
        install_sym_hook(g_descendant_hook, base, "IsDescendantLayer", reinterpret_cast<void*>(&detour_is_descendant_layer), kRvaIsDescendantLayer, kPrologueIsDescendantLayer, sizeof(kPrologueIsDescendantLayer))) {
        g_orig_descendant = reinterpret_cast<IsDescendantLayerFn>(g_descendant_hook.trampoline());
        ++active;
        log_init("[CSP-Turbo v2.3] Engine 13 ACTIVE: Zero-Atomic IsDescendantLayer DFS (0x1422A1100).");
    } else {
        log_init("[CSP-Turbo v2.3] Engine 13 SKIPPED: prologue mismatch.");
    }

    // Engine 14: Lock-Free Work-Stealing ParallelFor (0x1432E4170)
    if (install_sym_hook(g_parallel_for_hook, base, "ParallelFor", reinterpret_cast<void*>(&detour_parallel_for), kRvaParallelFor, kPrologueParallelFor, sizeof(kPrologueParallelFor))) {
        g_orig_parallel_for = reinterpret_cast<ParallelForFn>(g_parallel_for_hook.trampoline());
        ++active;
        log_init("[CSP-Turbo v2.4] Engine 14 ACTIVE: Lock-Free Work-Stealing ParallelFor (0x1432E4170).");
    } else {
        log_init("[CSP-Turbo v2.4] Engine 14 SKIPPED: prologue mismatch.");
    }

    // Engine 15 v3 + Engine 25: Animation-Safe Composite Tile Cache + Lock-Free Direct AVX2 Tile Renderer
    if (g_sym_table.require_engine("Engine 15/25 (Composite Tile Cache + Direct Renderer)",
            {"CompositeLayerStackIntoOffscreen"},
            {"SharedPtr::Dtor", "TileAcc::Ctor", "TileAcc::Dtor", "TileAcc::LockRect", "TileAcc::Seek",
             "TileIter::CtorAll", "TileIter::Next", "MipLevel::GetScale", "PWLayer::IsPassthrough",
             "PWLayer::HasFlag", "PWLayer::HasProp", "PropBag::GetInt32", "PropBag::GetColor",
             "PWLayer::GetPropPtr", "PWLayer::GetPropCb20", "PWLayer::GetPropSp",
             "Paper::Cb20", "LayerEffect::Cb50"},
            {},
            {"PWLayer.folder_flags", "PWLayer.children_beg", "PWLayer.children_end", "PWLayer.uuid_lo"},
            {},
            is_hot_reload ? nullptr : &log_init) &&
        install_sym_hook(g_composite_stack_hook, base, "CompositeLayerStackIntoOffscreen",
                         reinterpret_cast<void*>(&detour_composite_stack),
                         kRvaCompositeStack, kPrologueCompositeStack, sizeof(kPrologueCompositeStack))) {
        g_orig_composite_stack = reinterpret_cast<CompositeStackFn>(g_composite_stack_hook.trampoline());
        {
            RunningFileHistoryEngine::HistoryPreviewHostCallbacks pcbs{};
            pcbs.orig_composite_stack = g_orig_composite_stack;
            pcbs.enter_isolated_render_scope = +[]() noexcept {
                ++t_in_pure_ui_overlay_op;
                ++t_in_composite_or_3d;
            };
            pcbs.leave_isolated_render_scope = +[]() noexcept {
                --t_in_composite_or_3d;
                --t_in_pure_ui_overlay_op;
            };
            pcbs.is_composite_unsafe_now = +[]() noexcept -> bool {
                return (t_in_composite_or_3d > 0) ||
                       (g_in_playback_prerender.load(std::memory_order_relaxed) > 0) ||
                       timeline_3d_state().is_active_brush_stroke(400ULL);
            };
            g_file_history.bind_preview_host_callbacks(pcbs);
        }
        active += 2; // Engine 15 v3 (Tile Cache) + Engine 25 (Lock-Free Direct AVX2 Renderer)
        if (install_sym_hook(g_brush_mouse_down_hook, base, "PWBrushTool::MouseDown",
                             reinterpret_cast<void*>(&detour_brush_mouse_down),
                             kRvaBrushMouseDown, kPrologueBrushMouseDown, sizeof(kPrologueBrushMouseDown))) {
            g_orig_brush_mouse_down = reinterpret_cast<BrushToolMouseFn>(g_brush_mouse_down_hook.trampoline());
        }
        if (install_sym_hook(g_brush_mouse_up_hook, base, "PWBrushTool::MouseUp",
                             reinterpret_cast<void*>(&detour_brush_mouse_up),
                             kRvaBrushMouseUp, kPrologueBrushMouseUp, sizeof(kPrologueBrushMouseUp))) {
            g_orig_brush_mouse_up = reinterpret_cast<BrushToolMouseFn>(g_brush_mouse_up_hook.trampoline());
        }
        if (install_sym_hook(g_brush_mouse_drag_hook, base, "PWBrushTool::MouseDrag",
                             reinterpret_cast<void*>(&detour_brush_mouse_drag),
                             kRvaBrushMouseDrag, kPrologueBrushMouseDrag, sizeof(kPrologueBrushMouseDrag))) {
            g_orig_brush_mouse_drag = reinterpret_cast<BrushToolMouseFn>(g_brush_mouse_drag_hook.trampoline());
        }
        if (install_sym_hook(g_brush_update_sl_preview_hook, base, "PWBrushTool::UpdateStraightLinePreview",
                             reinterpret_cast<void*>(&detour_brush_update_straight_line_preview),
                             kRvaBrushUpdateStraightLinePreview, kPrologueBrushUpdateStraightLinePreview,
                             sizeof(kPrologueBrushUpdateStraightLinePreview))) {
            g_orig_brush_update_sl_preview = reinterpret_cast<BrushUpdateSlPreviewFn>(g_brush_update_sl_preview_hook.trampoline());
            if (install_sym_hook(g_tool_mgr_update_cursor_hook, base, "PWToolManager::UpdateCursor",
                                 reinterpret_cast<void*>(&detour_tool_mgr_update_cursor),
                                 kRvaToolMgrUpdateCursor, kPrologueToolMgrUpdateCursor,
                                 sizeof(kPrologueToolMgrUpdateCursor))) {
                g_orig_tool_mgr_update_cursor = reinterpret_cast<ToolMgrUpdateCursorFn>(g_tool_mgr_update_cursor_hook.trampoline());
            }
        }
        if (install_sym_hook(g_brush_draw_straight_line_hook, base, "PWBrushToolStroke::DrawStraightLine",
                             reinterpret_cast<void*>(&detour_brush_draw_straight_line),
                             kRvaBrushDrawStraightLine, kPrologueBrushDrawStraightLine, sizeof(kPrologueBrushDrawStraightLine)) &&
            install_sym_hook_rip(g_stroke_finish_points_hook, base, "PWVectorStroke::FinishPoints",
                                 reinterpret_cast<void*>(&detour_stroke_finish_points), 12,
                                 kRvaStrokeFinishPoints, kPrologueStrokeFinishPoints, sizeof(kPrologueStrokeFinishPoints))) {
            g_orig_brush_draw_straight_line = reinterpret_cast<BrushDrawStraightLineFn>(g_brush_draw_straight_line_hook.trampoline());
            g_orig_stroke_finish_points     = reinterpret_cast<StrokeFinishPointsFn>(g_stroke_finish_points_hook.trampoline());
            if (install_sym_hook(g_tool_ctx_is_mod_active_hook, base, "ToolCtx::IsModifierActive",
                                 reinterpret_cast<void*>(&detour_tool_ctx_is_modifier_active),
                                 kRvaToolCtxIsModActive, kPrologueToolCtxIsModActive, sizeof(kPrologueToolCtxIsModActive))) {
                g_orig_tool_ctx_is_mod_active = reinterpret_cast<ToolCtxIsModActiveFn>(g_tool_ctx_is_mod_active_hook.trampoline());
            }
            ++active;
            if (!is_hot_reload) {
                log_init(g_orig_tool_ctx_is_mod_active
                    ? "[CSP-Turbo v3.8.4] Shift-Line Pressure ACTIVE: PWBrushTool::MouseDrag + DrawStraightLine (0x14326A270) + FinishPoints (0x142412A90) + Deferred Point-B Capture (ToolCtx::IsModifierActive 0x142B0CCF0)."
                    : "[CSP-Turbo v3.8.4] Shift-Line Pressure ACTIVE: PWBrushTool::MouseDrag + DrawStraightLine (0x14326A270) + FinishPoints (0x142412A90).");
            }
        }
        log_init("[CSP-Turbo v3.7.2] Engine 15 v4 + Engine 25 ACTIVE: PWTimeLineFrame Cache + Held-Frame Dedup + Zero-Syscall Brush Tracker.");
    } else {
        log_init("[CSP-Turbo v3.7.2] Engine 15/25 SKIPPED: prologue mismatch.");
    }

    // Engine 10b: Zero-Spill AVX2/SSE4.1 Bilinear4_Helper (0x14343CB20)
    if (install_sym_hook(g_bilinear4_helper_hook, base, "Bilinear4_Helper", reinterpret_cast<void*>(&detour_bilinear4_helper), kRvaBilinear4Helper, kPrologueBilinear4Helper, sizeof(kPrologueBilinear4Helper))) {
        g_orig_bilinear4_helper = reinterpret_cast<Bilinear4HelperFn>(g_bilinear4_helper_hook.trampoline());
        ++active;
        log_init("[CSP-Turbo v2.5] Engine 10b ACTIVE: Zero-Spill AVX2/SSE4.1 Bilinear4_Helper (0x14343CB20).");
    } else {
        log_init("[CSP-Turbo v2.5] Engine 10b SKIPPED: prologue mismatch.");
    }

    // Engine 16: Tile-Coherent Scanline & Bresenham Alpha-Zero
    g_fn_lock_seek = g_sym_table.helper_fn<LockSeekFn>("TileAcc::Seek");
    if (g_fn_lock_seek &&
        install_sym_hook(g_line_alpha_zero_hook, base, "DrawLineAlphaZero", reinterpret_cast<void*>(&detour_draw_line_alpha_zero), kRvaDrawLineAlphaZero, kPrologueDrawLineAlphaZero, sizeof(kPrologueDrawLineAlphaZero))) {
        g_orig_line_alpha_zero = reinterpret_cast<DrawLineAlphaZeroFn>(g_line_alpha_zero_hook.trampoline());
        ++active;
        log_init("[CSP-Turbo v2.5] Engine 16 ACTIVE: Tile-Coherent Scanline/Bresenham Alpha-Zero (0x1433CE760).");
    } else {
        log_init("[CSP-Turbo v2.5] Engine 16 SKIPPED: prologue mismatch.");
    }

    // Engine 17: Single-BitBlt Batched Canvas/UI Screen Blit (0x141B443A0 + Permanent Indirect GDI32 IAT)
    {
        void* orig_sdi = nullptr;
        void* orig_scr = nullptr;
        if (g_hot_pool &&
            install_sym_hook(g_screen_blit_hook, base, "ScreenBlitOffscreenToHDC", reinterpret_cast<void*>(&detour_screen_blit), kRvaScreenBlit, kPrologueScreenBlit, sizeof(kPrologueScreenBlit))) {
            g_orig_screen_blit = reinterpret_cast<ScreenBlitFn>(g_screen_blit_hook.trampoline());
            const bool ok_sdi = g_hot_pool->register_or_swap_iat(
                hMain, "GDI32.dll", "StretchDIBits",
                reinterpret_cast<void*>(&iat_StretchDIBits), g_my_generation, &orig_sdi);
            const bool ok_scr = g_hot_pool->register_or_swap_iat(
                hMain, "GDI32.dll", "SelectClipRgn",
                reinterpret_cast<void*>(&iat_SelectClipRgn), g_my_generation, &orig_scr);
            if (ok_sdi && ok_scr) {
                g_orig_StretchDIBits = reinterpret_cast<StretchDIBitsFn>(orig_sdi);
                g_orig_SelectClipRgn = reinterpret_cast<SelectClipRgnFn>(orig_scr);
                ++active;
                if (!is_hot_reload) {
                    log_init("[CSP-Turbo v3.5.6] Engine 17 ACTIVE: Single-BitBlt Batched Screen Blit (0x141B443A0 + Indirect GDI32 IAT).");
                }
            } else {
                g_screen_blit_hook.uninstall();
                log_init("[CSP-Turbo v3.5.6] Engine 17 SKIPPED: Indirect GDI32 IAT failed.");
            }
        } else {
            log_init("[CSP-Turbo v3.5.6] Engine 17 SKIPPED: prologue mismatch.");
        }
    }

    // Engine 18: SQLite winAccess Negative -journal Cache for Read-Only DBs (0x143469970)
    if (install_sym_hook_rip(g_sqlite_winaccess_hook, base, "SQLite::winAccess", reinterpret_cast<void*>(&detour_sqlite_winaccess), 12, kRvaSqliteWinAccess, kPrologueSqliteWinAccess, sizeof(kPrologueSqliteWinAccess))) {
        g_orig_sqlite_winaccess = reinterpret_cast<SqliteWinAccessFn>(g_sqlite_winaccess_hook.trampoline());
        ++active;
        log_init("[CSP-Turbo v2.6] Engine 18 ACTIVE: Hardened SQLite winAccess Read-Only -journal Cache (0x143469970).");
    } else {
        log_init("[CSP-Turbo v2.6] Engine 18 SKIPPED: prologue mismatch.");
    }

    // Engine 19: Burst-Coalescing InvalidateRect Guard (0x141B4EBB5)
    if (install_sym_hook_rip(g_invalidate_rect_hook, base, "InvalidateRectInner", reinterpret_cast<void*>(&detour_invalidate_rect_inner), 4, kRvaInvalidateRectInner, kPrologueInvalidateRectInner, sizeof(kPrologueInvalidateRectInner))) {
        g_orig_invalidate_rect = reinterpret_cast<InvalidateRectInnerFn>(g_invalidate_rect_hook.trampoline());
        ++active;
        log_init("[CSP-Turbo v2.6] Engine 19 ACTIVE: Burst-Coalescing InvalidateRect Guard (0x141B4EBB5).");
    } else {
        log_init("[CSP-Turbo v2.6] Engine 19 SKIPPED: prologue mismatch.");
    }

    // Engine 20: COMCTL32 Tooltip O(N^2) Storm Guard (0x141B42650)
    if (install_sym_hook(g_tooltip_add_hook, base, "TooltipAdd", reinterpret_cast<void*>(&detour_tooltip_add), kRvaTooltipAdd, kPrologueTooltipAdd, sizeof(kPrologueTooltipAdd))) {
        g_orig_tooltip_add = reinterpret_cast<TooltipAddFn>(g_tooltip_add_hook.trampoline());
        ++active;
        log_init("[CSP-Turbo v2.6] Engine 20 ACTIVE: COMCTL32 Tooltip O(N^2) Storm Guard (0x141B42650).");
    } else {
        log_init("[CSP-Turbo v2.6] Engine 20 SKIPPED: prologue mismatch.");
    }

    // Engine 21a: GetSlateDeviceUseScaling TTL Cache + PrefDB write invalidators (CSP 5.2.1.0)
    {
        const bool ok_w1 = install_sym_hook(g_prefdb_drop_write1_hook, base, "PrefDB::Write1",
            reinterpret_cast<void*>(&detour_prefdb_drop_write1),
            kRvaPrefDbDropWrite1, kProloguePrefDbDropWrite1, sizeof(kProloguePrefDbDropWrite1));
        const bool ok_w2 = install_sym_hook(g_prefdb_write2_hook, base, "PrefDB::Write2",
            reinterpret_cast<void*>(&detour_prefdb_write2),
            kRvaPrefDbWrite2, kProloguePrefDbWrite2, sizeof(kProloguePrefDbWrite2));
        if (ok_w1) g_orig_prefdb_drop_write1 = reinterpret_cast<PrefDbDropOrWriteFn>(g_prefdb_drop_write1_hook.trampoline());
        if (ok_w2) g_orig_prefdb_write2      = reinterpret_cast<PrefDbWrite2Fn>(g_prefdb_write2_hook.trampoline());

        if (ok_w1 && ok_w2 &&
            install_sym_hook(g_get_slate_hook, base, "GetSlateDeviceUseScaling", reinterpret_cast<void*>(&detour_get_slate_scaling),
                             kRvaGetSlateScaling, kPrologueGetSlateScaling, sizeof(kPrologueGetSlateScaling))) {
            g_orig_get_slate = reinterpret_cast<GetSlateScalingFn>(g_get_slate_hook.trampoline());
            ++active;
            log_init("[CSP-Turbo v3.7.1] Engine 21a ACTIVE: GetSlateDeviceUseScaling TTL Cache + PrefDB Write Invalidators.");
        } else {
            if (ok_w1) g_prefdb_drop_write1_hook.uninstall();
            if (ok_w2) g_prefdb_write2_hook.uninstall();
            log_init("[CSP-Turbo v3.7.1] Engine 21a SKIPPED: prologue mismatch.");
        }
    }

    // Engine 21b: SQLiteConn::EnsureTableColumnsCached Bug Fix (0x143418CD0)
    if (install_sym_hook(g_ensure_table_cols_hook, base, "EnsureTableColumnsCached", reinterpret_cast<void*>(&detour_ensure_table_cols), kRvaEnsureTableCols, kPrologueEnsureTableCols, sizeof(kPrologueEnsureTableCols))) {
        g_orig_ensure_table_cols = reinterpret_cast<EnsureTableColsFn>(g_ensure_table_cols_hook.trampoline());
        ++active;
        log_init("[CSP-Turbo v2.7] Engine 21b ACTIVE: SQLiteConn::EnsureTableColumnsCached O(1) Live-Proof Fix (0x143418CD0).");
    } else {
        log_init("[CSP-Turbo v2.7] Engine 21b SKIPPED: prologue mismatch.");
    }

    // Engine 22: Lock-Free boost::call_once Symbol ID Fast Path (0x1419E58F0 / 0x1419E5870 / 0x1419E58B0)
    {
        const bool ok_g = install_sym_hook(g_sym_id_get_hook, base, "SymId::Get", reinterpret_cast<void*>(&detour_sym_id_get), kRvaSymIdGet, kPrologueSymIdGet, sizeof(kPrologueSymIdGet));
        const bool ok_e = install_sym_hook(g_sym_id_eq_hook, base, "SymId::Eq", reinterpret_cast<void*>(&detour_sym_id_eq), kRvaSymIdEq, kPrologueSymIdEq, sizeof(kPrologueSymIdEq));
        const bool ok_n = install_sym_hook(g_sym_id_neq_hook, base, "SymId::Neq", reinterpret_cast<void*>(&detour_sym_id_neq), kRvaSymIdNeq, kPrologueSymIdNeq, sizeof(kPrologueSymIdNeq));
        if (ok_g) g_orig_sym_id_get = reinterpret_cast<SymIdGetFn>(g_sym_id_get_hook.trampoline());
        if (ok_e) g_orig_sym_id_eq  = reinterpret_cast<SymIdCmpFn>(g_sym_id_eq_hook.trampoline());
        if (ok_n) g_orig_sym_id_neq = reinterpret_cast<SymIdCmpFn>(g_sym_id_neq_hook.trampoline());
        if (ok_g && ok_e && ok_n) {
            ++active;
            log_init("[CSP-Turbo v2.7] Engine 22 ACTIVE: Lock-Free Symbol ID Fast Path (0x1419E58F0/870/8B0).");
        } else {
            log_init("[CSP-Turbo v2.7] Engine 22 PARTIAL/SKIPPED: prologue mismatch.");
        }
    }

    // Engine 23: Zero-Atomic O(1) FindLayerItem (CSP 5.2.1.0 @ 0x37B5840)
    if (install_sym_hook(g_find_layer_item_hook, base, "FindLayerItem", reinterpret_cast<void*>(&detour_find_layer_item),
                         kRvaFindLayerItem, kPrologueFindLayerItem, sizeof(kPrologueFindLayerItem))) {
        g_orig_find_layer_item = reinterpret_cast<FindLayerItemFn>(g_find_layer_item_hook.trampoline());
        ++active;
        log_init("[CSP-Turbo v3.7.1] Engine 23 ACTIVE: Zero-Atomic O(1) FindLayerItem Scan.");
    } else {
        log_init("[CSP-Turbo v3.7.1] Engine 23 SKIPPED: prologue mismatch.");
    }

    // Engine 24 (v3.7.2): Adaptive TTAS _mm_pause() SpinLock across ALL 3 CSP 5.2.1.0 variants!
    {
        const bool ok_s1 = install_sym_hook(g_spinlock_hook, base, "SpinLock::Lock",
                                            reinterpret_cast<void*>(&detour_spinlock_lock),
                                            kRvaSpinLockLock, kPrologueSpinLockLock, sizeof(kPrologueSpinLockLock));
        const bool ok_s2 = install_sym_hook(g_spinlock_uncond_hook, base, "SpinLock::LockUnconditional",
                                            reinterpret_cast<void*>(&detour_spinlock_uncond),
                                            kRvaSpinLockUncond, kPrologueSpinLockUncond, sizeof(kPrologueSpinLockUncond));
        const bool ok_s3 = install_sym_hook(g_spinlock_retry_hook, base, "SpinLock::LockRetryN",
                                            reinterpret_cast<void*>(&detour_spinlock_retry_n),
                                            kRvaSpinLockRetryN, kPrologueSpinLockRetryN, sizeof(kPrologueSpinLockRetryN));
        if (ok_s1) g_orig_spinlock        = reinterpret_cast<SpinLockLockFn>(g_spinlock_hook.trampoline());
        if (ok_s2) g_orig_spinlock_uncond = reinterpret_cast<SpinLockUncondFn>(g_spinlock_uncond_hook.trampoline());
        if (ok_s3) g_orig_spinlock_retry  = reinterpret_cast<SpinLockRetryNFn>(g_spinlock_retry_hook.trampoline());
        if (ok_s1 || ok_s2 || ok_s3) {
            ++active;
            log_init("[CSP-Turbo v3.7.2] Engine 24 ACTIVE: Adaptive TTAS SpinLock (Lock + LockUnconditional + LockRetryN, SwitchToThread/Sleep(1)).");
        } else {
            log_init("[CSP-Turbo v3.7.2] Engine 24 SKIPPED: prologue mismatch.");
        }
    }

    // Engine 26: Scanline-Coherent AVX2 Nearest/Affine Viewport Resampler (no-bg 0x34CCFB0 + live 0x34CE130!)
    if (install_sym_hook(g_viewport_nearest_hook, base, "ViewportNearestResample", reinterpret_cast<void*>(&detour_viewport_nearest), kRvaViewportNearest, kPrologueViewportNearest, sizeof(kPrologueViewportNearest))) {
        g_orig_viewport_nearest = reinterpret_cast<ViewportNearestFn>(g_viewport_nearest_hook.trampoline());
        ++active;
        log_init("[CSP-Turbo v3.7.1] Engine 26 ACTIVE: Scanline-Coherent AVX2 Nearest Viewport Resampler.");
    } else {
        log_init("[CSP-Turbo v3.7.1] Engine 26 SKIPPED: prologue mismatch.");
    }
    if (install_sym_hook(g_viewport_nearest_live_hook, base, "ViewportNearestResampleLive", reinterpret_cast<void*>(&detour_viewport_nearest_live), kRvaViewportNearestLive, kPrologueViewportNearestLive, sizeof(kPrologueViewportNearestLive))) {
        g_orig_viewport_nearest_live = reinterpret_cast<ViewportNearestFn>(g_viewport_nearest_live_hook.trampoline());
        ++active;
        log_init("[CSP-Turbo v3.7.34] Engine 26b ACTIVE: Live Scanline-Coherent AVX2 Nearest Viewport Resampler (0x34CE130).");
    } else {
        log_init("[CSP-Turbo v3.7.34] Engine 26b SKIPPED: prologue mismatch.");
    }

    // Engine 27: Lock-Striped Virtual Memory Tile Slab Pool
    {
        const bool ok_va = install_sym_hook(g_virt_alloc_hook, base, "VirtAllocWrap",
                                            reinterpret_cast<void*>(&detour_virt_alloc_wrap),
                                            kRvaVirtAllocWrap, kPrologueVirtAllocWrap, sizeof(kPrologueVirtAllocWrap));
        const bool ok_vf = install_sym_hook(g_virt_free_hook, base, "VirtFreeWrap",
                                            reinterpret_cast<void*>(&detour_virt_free_wrap),
                                            kRvaVirtFreeWrap, kPrologueVirtFreeWrap, sizeof(kPrologueVirtFreeWrap));
        if (ok_va && ok_vf) {
            ++active;
            log_init("[CSP-Turbo v3.7.1] Engine 27 ACTIVE: Lock-Striped Virtual Tile Slab Pool.");
            if (install_sym_hook(g_tile_cursor_lock_hook, base, "TileCursor::LockCurrentTile",
                                 reinterpret_cast<void*>(&detour_tile_cursor_lock_current),
                                 kRvaTileCursorLockCurrent, kPrologueTileCursorLockCurrent, sizeof(kPrologueTileCursorLockCurrent))) {
                g_orig_tile_cursor_lock = reinterpret_cast<TileCursorLockCurrentFn>(g_tile_cursor_lock_hook.trampoline());
                ++active;
                log_init("[CSP-Turbo v3.7.51] Engine 27v3 ACTIVE: TileCursor::LockCurrentTile Read-Scratch Zero-Skip (0x34AE200).");
            }
        } else {
            if (ok_va) g_virt_alloc_hook.uninstall();
            if (ok_vf) g_virt_free_hook.uninstall();
            log_init("[CSP-Turbo v3.7.1] Engine 27 SKIPPED: prologue mismatch.");
        }
    }

    // Engine 15 v4 Write-Invalidator: TileEntry::UnlockWrite
    if (g_fn_tb_unlock && g_fn_rw_unlock &&
        install_sym_hook(g_tile_unlock_write_hook, base, "TileEntry::UnlockWrite",
                         reinterpret_cast<void*>(&detour_tile_unlock_write),
                         kRvaTileUnlockWrite, kPrologueTileUnlockWrite, sizeof(kPrologueTileUnlockWrite))) {
        log_init("[CSP-Turbo v3.7.1] Engine 15 v4 Write-Invalidator ACTIVE: TileEntry::UnlockWrite.");
    } else {
        log_init("[CSP-Turbo v3.7.1] Engine 15 v4 Write-Invalidator SKIPPED: prologue mismatch.");
    }

    // Feature 1 (v3.5.14): Removed from File -> Preferences! All settings live in Window -> CSP Turbo -> Turbo Settings tab.
    // On live hot-reload over an older Gen 0 that hooked Preferences, swap those 3 slots to pure pass-throughs immediately.
    if (is_hot_reload) {
        const bool ok_dm = g_pref_domodal_hook.install(base + kRvaPrefDoModal, reinterpret_cast<void*>(&detour_pref_domodal),
                                                       kProloguePrefDoModal, sizeof(kProloguePrefDoModal));
        const bool ok_ly = g_pref_layout_hook.install(base + kRvaPrefLayoutInit, reinterpret_cast<void*>(&detour_pref_layout_init),
                                                      kProloguePrefLayoutInit, sizeof(kProloguePrefLayoutInit));
        const bool ok_up = g_pref_update_page_hook.install(base + kRvaPrefUpdatePage, reinterpret_cast<void*>(&detour_pref_update_page),
                                                           kProloguePrefUpdatePage, sizeof(kProloguePrefUpdatePage));
        if (ok_dm) g_orig_pref_domodal     = reinterpret_cast<PrefDoModalFn>(g_pref_domodal_hook.trampoline());
        if (ok_ly) g_orig_pref_layout      = reinterpret_cast<PrefLayoutAndInitFn>(g_pref_layout_hook.trampoline());
        if (ok_up) g_orig_pref_update_page = reinterpret_cast<PrefUpdatePageFn>(g_pref_update_page_hook.trampoline());
        log_init("[CSP-Turbo v3.5.14] Preferences menu Turbo section disabled live (all options moved to CSP Turbo -> Turbo Settings tab).");
    }

    // Feature 2 & Feature 11: Auto-Switch Tool + Expanded Auto-Actions (atomic multi-symbol gate)
    if (g_sym_table.require_engine("Feature 2 & 11 (Auto-Tool + Expanded Actions)",
            {"PWCanvasModel::SetCurrentLayer", "PWLayerManager::SetCurrentLayer", "PWToolManager::SelectSubTool"},
            {"PWToolManager::GetMainToolMgr", "PWToolManager::FindNodeByUuid", "SubToolNode::GetVData"},
            {},
            {"PWLayer.folder_flags", "PWLayer.parent_px", "PWLayer.parent_ctrl",
             "PWLayer.children_beg", "PWLayer.children_end", "PWLayer.uuid_lo", "PWLayer.uuid_hi"},
            {},
            is_hot_reload ? nullptr : &log_init))
    {
        const bool ok_cm = install_sym_hook(g_canvas_setcur_hook, base, "PWCanvasModel::SetCurrentLayer", reinterpret_cast<void*>(&detour_canvas_set_cur_layer), kRvaCanvasModelSetCur, kPrologueCanvasModelSetCur, sizeof(kPrologueCanvasModelSetCur));
        const bool ok_lm = install_sym_hook(g_layer_mgr_setcur_hook, base, "PWLayerManager::SetCurrentLayer", reinterpret_cast<void*>(&detour_layer_mgr_set_cur), kRvaLayerMgrSetCur, kPrologueLayerMgrSetCur, sizeof(kPrologueLayerMgrSetCur));
        const bool ok_st = install_sym_hook(g_select_subtool_hook, base, "PWToolManager::SelectSubTool", reinterpret_cast<void*>(&detour_select_subtool), kRvaSelectSubTool, kPrologueSelectSubTool, sizeof(kPrologueSelectSubTool));
        const bool ok_tp = install_sym_hook(g_tool_prop_notify_hook, base, "PWToolManager::NotifyVariantPropChanged", reinterpret_cast<void*>(&detour_tool_prop_notify), kRvaNotifyVariantPropChanged, kPrologueNotifyVariantPropChanged, sizeof(kPrologueNotifyVariantPropChanged));
        if (ok_lm && ok_st) {
            if (ok_cm) g_orig_canvas_setcur_layer = reinterpret_cast<CanvasModelSetCurLayerFn>(g_canvas_setcur_hook.trampoline());
            g_orig_layer_mgr_cur   = reinterpret_cast<LayerMgrSetCurFn>(g_layer_mgr_setcur_hook.trampoline());
            g_orig_select_subtool  = reinterpret_cast<SelectSubToolFn>(g_select_subtool_hook.trampoline());
            if (ok_tp) g_orig_tool_prop_notify = reinterpret_cast<ToolPropNotifyFn>(g_tool_prop_notify_hook.trampoline());
            ++active;
            log_init("[CSP-Turbo v3.7.24] Feature 11 ACTIVE: Expanded Auto-Actions + Full Recorder (0x2AB7E30 / 0x2349C30 / 0x2B210C0 / 0x2B20240).");
        } else {
            if (ok_cm) g_canvas_setcur_hook.uninstall();
            if (ok_lm) g_layer_mgr_setcur_hook.uninstall();
            if (ok_st) g_select_subtool_hook.uninstall();
            if (ok_tp) g_tool_prop_notify_hook.uninstall();
            log_init("[CSP-Turbo v3.7.24] Feature 11 SKIPPED: prologue mismatch.");
        }
    }

    // Feature 11b (v3.7.1): Native CSP Shortcut Settings -> Auto actions -> "Turbo+ Actions" + Cmd::Inner dispatch
    if (g_sym_table.require_engine("Feature 11b (Shortcut Settings Turbo+ Actions)",
            {"AutoActionMgr::GetAutoActionMenu", "Cmd::Inner"},
            {"EvtId::Register", "EvtId::Get", "OperatorNew", "PWMenu::Ctor", "PWMenu::WrapSharedPtr",
             "PWMenuItem::Create", "PWMenuItem::SetSubMenu", "PWMenu::AddItem",
             "PWString::CtorDefault", "PWString::AssignUtf16", "PWString::Dtor", "SharedPtr::Dtor"},
            {}, {}, {},
            is_hot_reload ? nullptr : &log_init))
    {
        ensure_turbo_action_evt_ids_registered();
        const bool ok_aa = install_sym_hook(g_get_auto_action_menu_hook, base, "AutoActionMgr::GetAutoActionMenu",
                                            reinterpret_cast<void*>(&detour_get_auto_action_menu),
                                            kRvaGetAutoActionMenu, kPrologueGetAutoActionMenu, sizeof(kPrologueGetAutoActionMenu));
        const bool ok_ci = install_sym_hook(g_cmd_inner_hook, base, "Cmd::Inner",
                                            reinterpret_cast<void*>(&detour_cmd_inner),
                                            kRvaCmdInner, kPrologueCmdInner, sizeof(kPrologueCmdInner));
        if (ok_aa && ok_ci) {
            g_orig_get_auto_action_menu = reinterpret_cast<GetAutoActionMenuFn>(g_get_auto_action_menu_hook.trampoline());
            g_orig_cmd_inner            = reinterpret_cast<CmdInnerFn>(g_cmd_inner_hook.trampoline());
            ++active;
            if (!is_hot_reload) {
                log_init("[CSP-Turbo v3.7.1] Feature 11b ACTIVE: Turbo+ Actions registered in Shortcut Settings -> Auto actions.");
            }
        } else {
            if (ok_aa) g_get_auto_action_menu_hook.uninstall();
            if (ok_ci) g_cmd_inner_hook.uninstall();
            log_init("[CSP-Turbo v3.7.1] Feature 11b SKIPPED: prologue mismatch.");
        }
    }

    // Engine 28: Fast Zero-Alloc RFC 1951 Inflate (PWZLib::InflateCore @ 0x3416270)
    if (install_sym_hook(g_pwzlib_inflate_hook, base, "PWZLib::InflateCore", reinterpret_cast<void*>(&detour_pwzlib_inflate_core), kRvaPWZLibInflateCore, kProloguePWZLibInflateCore, sizeof(kProloguePWZLibInflateCore))) {
        g_orig_pwzlib_inflate = reinterpret_cast<PWZLibInflateCoreFn>(g_pwzlib_inflate_hook.trampoline());
        ++active;
        log_init("[CSP-Turbo v3.2] Engine 28 ACTIVE: Fast Zero-Alloc RFC 1951 Inflate (0x143416270).");
    } else {
        log_init("[CSP-Turbo v3.2] Engine 28 SKIPPED: prologue mismatch.");
    }

    // Engine 29: AVX2 SIMD Adler-32 for .clip load/save (PWZLib::Adler32 @ 0x3415DB0)
    if (install_sym_hook(g_pwzlib_adler32_hook, base, "PWZLib::Adler32", reinterpret_cast<void*>(&detour_pwzlib_adler32), kRvaPWZLibAdler32, kProloguePWZLibAdler32, sizeof(kProloguePWZLibAdler32))) {
        g_orig_pwzlib_adler32 = reinterpret_cast<PWZLibAdler32Fn>(g_pwzlib_adler32_hook.trampoline());
        ++active;
        log_init("[CSP-Turbo v3.2] Engine 29 ACTIVE: AVX2 SIMD Adler-32 .clip Checksums (0x143415DB0).");
    } else {
        log_init("[CSP-Turbo v3.2] Engine 29 SKIPPED: prologue mismatch.");
    }

    // Engine 30: Sequential-Scan File I/O Booster (PWFile::CreateFileW_Wrapper @ 0x20FDD20 + Indirect CreateFileW IAT)
    {
        void* orig_cfw = nullptr;
        const bool ok_cf = install_sym_hook(g_pwfile_create_hook, base, "PWFile::CreateFileW_Wrapper", reinterpret_cast<void*>(&detour_pwfile_create_wrapper), kRvaPWFileCreateWrap, kProloguePWFileCreateWrap, sizeof(kProloguePWFileCreateWrap));
        const bool ok_iat = ok_cf && g_hot_pool && g_hot_pool->register_or_swap_iat(
            hMain, "KERNEL32.dll", "CreateFileW",
            reinterpret_cast<void*>(&iat_CreateFileW), g_my_generation, &orig_cfw);
        if (ok_cf && ok_iat) {
            g_orig_CreateFileW   = reinterpret_cast<CreateFileWFn>(orig_cfw);
            g_orig_pwfile_create = reinterpret_cast<PWFileCreateWrapperFn>(g_pwfile_create_hook.trampoline());
            ++active;
            if (!is_hot_reload) {
                log_init("[CSP-Turbo v3.5.6] Engine 30 ACTIVE: Sequential-Scan File I/O Booster (0x1420FDD20 + Indirect CreateFileW IAT).");
            }
        } else {
            if (ok_cf) g_pwfile_create_hook.uninstall();
            log_init("[CSP-Turbo v3.5.6] Engine 30 SKIPPED: prologue/IAT mismatch.");
        }
    }

    // Engine 31a: Startup Empty-List Font Enumeration Skip (AddFontResourceExW_Loop @ 0x1B6B460)
    if (install_sym_hook(g_add_font_loop_hook, base, "AddFontResourceExW_Loop", reinterpret_cast<void*>(&detour_add_font_resource_loop), kRvaAddFontResLoop, kPrologueAddFontResLoop, sizeof(kPrologueAddFontResLoop))) {
        g_orig_add_font_loop = reinterpret_cast<AddFontResourceLoopFn>(g_add_font_loop_hook.trampoline());
        ++active;
        log_init("[CSP-Turbo v3.2] Engine 31a ACTIVE: Startup Empty-List Font Scan Skip (0x141B6B460).");
    } else {
        log_init("[CSP-Turbo v3.2] Engine 31a SKIPPED: prologue mismatch.");
    }

    // Feature 4 (v3.3): Running File History for .clip (atomic struct gate)
    if (g_sym_table.require_engine("Feature 4 (Running File History)",
            {"PWDBSQLiteChunk::Open", "PWDBSQLiteChunk::Close", "PWUndoModel::NotifySingle", "PWUndoModel::NotifyBatch", "URAutoRecoverySaver::OnTimer"},
            {"PWOffscreen::GetTileW", "PWOffscreen::GetTileH"}, {},
            {"PWLayer.uuid_lo", "PWLayer.parent_px", "PWLayer.parent_ctrl", "PWLayer.children_beg", "PWLayer.children_end"}, {},
            is_hot_reload ? nullptr : &log_init))
    {
        const bool ok_open  = install_sym_hook(g_db_chunk_open_hook, base, "PWDBSQLiteChunk::Open", reinterpret_cast<void*>(&detour_db_chunk_open), kRvaDbChunkOpen, kPrologueDbChunkOpen, sizeof(kPrologueDbChunkOpen));
        const bool ok_close = install_sym_hook(g_db_chunk_close_hook, base, "PWDBSQLiteChunk::Close", reinterpret_cast<void*>(&detour_db_chunk_close), kRvaDbChunkClose, kPrologueDbChunkClose, sizeof(kPrologueDbChunkClose));
        const bool ok_u1    = install_sym_hook(g_undo_notify1_hook, base, "PWUndoModel::NotifySingle", reinterpret_cast<void*>(&detour_undo_notify_single), kRvaUndoNotifySingle, kPrologueUndoNotifySingle, sizeof(kPrologueUndoNotifySingle));
        const bool ok_ub    = install_sym_hook(g_undo_notifyb_hook, base, "PWUndoModel::NotifyBatch", reinterpret_cast<void*>(&detour_undo_notify_batch), kRvaUndoNotifyBatch, kPrologueUndoNotifyBatch, sizeof(kPrologueUndoNotifyBatch));
        const bool ok_ar    = install_sym_hook(g_autorec_timer_hook, base, "URAutoRecoverySaver::OnTimer", reinterpret_cast<void*>(&detour_autorec_on_timer), kRvaAutoRecOnTimer, kPrologueAutoRecOnTimer, sizeof(kPrologueAutoRecOnTimer));
        if (ok_open && ok_close && ok_u1 && ok_ub && ok_ar) {
            g_orig_db_chunk_open  = reinterpret_cast<DbChunkOpenFn>(g_db_chunk_open_hook.trampoline());
            g_orig_db_chunk_close = reinterpret_cast<DbChunkCloseFn>(g_db_chunk_close_hook.trampoline());
            g_orig_undo_notify1   = reinterpret_cast<UndoNotify1Fn>(g_undo_notify1_hook.trampoline());
            g_orig_undo_notifyb   = reinterpret_cast<UndoNotifyBFn>(g_undo_notifyb_hook.trampoline());
            g_orig_autorec_timer  = reinterpret_cast<AutoRecTimerFn>(g_autorec_timer_hook.trampoline());
            ++active;
            log_init("[CSP-Turbo v3.3] Feature 4 ACTIVE: Running File History (0x143B47B10/6C0 + 0x141BD0C90/E80 + 0x1405E0D70).");
        } else {
            if (ok_open)  g_db_chunk_open_hook.uninstall();
            if (ok_close) g_db_chunk_close_hook.uninstall();
            if (ok_u1)    g_undo_notify1_hook.uninstall();
            if (ok_ub)    g_undo_notifyb_hook.uninstall();
            if (ok_ar)    g_autorec_timer_hook.uninstall();
            log_init("[CSP-Turbo v3.3] Feature 4 SKIPPED: prologue mismatch.");
        }
    }

    // Engine 32v2 (v3.7.3): 3D OpenGL State Shadowing + Post-ReadPixels glFinish Downgrade (CSP 5.2.1.0 IAT + GLEW .bss)
    // Default OFF in INI / Experimental tab (`accel_gl_state_shadow=0`, `accel_gl_readpixels_flush=0`).
    {
        const bool live_on = g_live_enabled.load(std::memory_order_relaxed);
        GlStateShadowTurbo::install(
            base, &g_stats,
            live_on && g_cfg.accel_gl_state_shadow,
            live_on && g_cfg.accel_gl_readpixels_flush,
            g_cfg.enable_stats,
            is_hot_reload
        );
        ++active;
        log_init("[CSP-Turbo v3.7.3] Engine 32v2 ACTIVE: 3D OpenGL State Shadowing (5.2.1.0 IAT + GLEW .bss, Experimental toggle).");
    }

    // Engine 33 (v3.7.2): Bit-Exact AVX2 + 64KB LUT 3D Readback Un-Premultiply (CSP 5.2.1.0 @ 0x26C3290)
    g_unpremul_3d.init(base);
    if (g_sym_table.require_engine("Engine 33 (3D Readback Unpremul)",
            {"Copy3DReadback"},
            {"TileAcc::Ctor", "TileAcc::Dtor", "TileAcc::LockRect", "TileAcc::Seek",
             "TileAcc::GetRgbPtr", "TileAcc::GetAlphaPtr", "TileAcc::GetRgbStride",
             "TileAcc::GetAlphaStride", "TileIter::CtorAll", "TileIter::Next", "PWOffscreen::MarkAllDirty"},
            {}, {}, {},
            is_hot_reload ? nullptr : &log_init) &&
        install_sym_hook(g_copy3d_readback_hook, base, "Copy3DReadback",
                         reinterpret_cast<void*>(&detour_copy_3d_readback),
                         kRvaCopy3DReadback, kPrologueCopy3DReadback, sizeof(kPrologueCopy3DReadback))) {
        g_orig_copy3d_readback = reinterpret_cast<Copy3DReadbackFn>(g_copy3d_readback_hook.trampoline());
        ++active;
        log_init("[CSP-Turbo v3.7.2] Engine 33 ACTIVE: Bit-Exact AVX2+LUT 3D Readback Un-Premultiply (0x26C3290).");
    } else {
        log_init("[CSP-Turbo v3.7.2] Engine 33 SKIPPED: prologue/symbol mismatch.");
    }

    // Engine 34a (v3.3.8): In-RAM ExternalChunk Index Cache (atomic 10-helper gate)
    if (g_sym_table.require_engine("Engine 34a (ExternalChunk Index)",
            {"PWDBSQLiteChunk::ReadChunkSlot", "PWDBSQLiteChunk::ExecChunkSqlRw", "sqlite3Close"},
            {"PWStream::Read", "PWStream::ReadBE64", "PWStream::Seek", "PWByteBuf::Resize",
             "sqlite3_prepare16_v2", "sqlite3_step", "sqlite3_column_int64",
             "sqlite3_column_text", "sqlite3_column_bytes", "sqlite3_finalize"},
            {}, {}, {}, is_hot_reload ? nullptr : &log_init))
    {
        const bool ok_r = install_sym_hook(g_read_chunk_slot_hook, base, "PWDBSQLiteChunk::ReadChunkSlot", reinterpret_cast<void*>(&detour_read_chunk_slot), kRvaReadChunkSlot, kPrologueReadChunkSlot, sizeof(kPrologueReadChunkSlot));
        const bool ok_w = install_sym_hook(g_exec_chunk_sql_rw_hook, base, "PWDBSQLiteChunk::ExecChunkSqlRw", reinterpret_cast<void*>(&detour_exec_chunk_sql_rw), kRvaExecChunkSqlRw, kPrologueExecChunkSqlRw, sizeof(kPrologueExecChunkSqlRw));
        const bool ok_c = install_sym_hook(g_sqlite_close_hook, base, "sqlite3Close", reinterpret_cast<void*>(&detour_sqlite_close_impl), kRvaSqliteCloseImpl, kPrologueSqliteCloseImpl, sizeof(kPrologueSqliteCloseImpl));
        if (ok_r && ok_w && ok_c) {
            g_orig_read_chunk_slot   = reinterpret_cast<ReadChunkSlotFn>(g_read_chunk_slot_hook.trampoline());
            g_orig_exec_chunk_sql_rw = reinterpret_cast<ExecChunkSqlRwFn>(g_exec_chunk_sql_rw_hook.trampoline());
            g_orig_sqlite_close      = reinterpret_cast<SqliteCloseImplFn>(g_sqlite_close_hook.trampoline());
            ++active;
            log_init("[CSP-Turbo v3.3.8] Engine 34a ACTIVE: In-RAM ExternalChunk Index Cache (0x143B4B060/4E010/4B09E0).");
        } else {
            if (ok_r) g_read_chunk_slot_hook.uninstall();
            if (ok_w) g_exec_chunk_sql_rw_hook.uninstall();
            if (ok_c) g_sqlite_close_hook.uninstall();
            log_init("[CSP-Turbo v3.3.8] Engine 34a SKIPPED: prologue mismatch.");
        }
    }

    // Engine 35a (v3.3.8): Lock-Free Ancestor Flag-0x16C Parent Walk (atomic struct gate)
    if (g_sym_table.require_engine("Engine 35a",
            {"PWLayer::HasAncestorFlag16C"}, {}, {},
            {"PWLayer.parent_px", "PWLayer.parent_ctrl"}, {}, &log_init) &&
        install_sym_hook(g_ancestor_flag_hook, base, "PWLayer::HasAncestorFlag16C", reinterpret_cast<void*>(&detour_ancestor_flag16c), kRvaAncestorFlag16C, kPrologueAncestorFlag16C, sizeof(kPrologueAncestorFlag16C))) {
        g_orig_ancestor_flag = reinterpret_cast<AncestorFlag16CFn>(g_ancestor_flag_hook.trampoline());
        ++active;
        log_init("[CSP-Turbo v3.3.8] Engine 35a ACTIVE: Lock-Free Ancestor Flag Walk (0x1422A2250).");
    } else {
        log_init("[CSP-Turbo v3.3.8] Engine 35a SKIPPED: prologue mismatch.");
    }

    // Engine 35b: AVX2 Offscreen Bounding-Box Scanner (CSP 5.2.1.0 @ 0x3452DA0)
    if (g_sym_table.require_engine("Engine 35b (OffscreenBoundsScan)",
            {"PWOffscreen::BoundsScan"},
            {"TileAcc::GetInfo", "TileAcc::Seek"}, {}, {}, {},
            is_hot_reload ? nullptr : &log_init) &&
        install_sym_hook(g_offscreen_bounds_hook, base, "PWOffscreen::BoundsScan", reinterpret_cast<void*>(&detour_offscreen_bounds_scan),
                         kRvaOffscreenBounds, kPrologueOffscreenBounds, sizeof(kPrologueOffscreenBounds))) {
        g_orig_offscreen_bounds = reinterpret_cast<OffscreenBoundsScanFn>(g_offscreen_bounds_hook.trampoline());
        ++active;
        log_init("[CSP-Turbo v3.7.1] Engine 35b ACTIVE: AVX2 Offscreen Bounds Scanner.");
    } else {
        log_init("[CSP-Turbo v3.7.1] Engine 35b SKIPPED: prologue mismatch.");
    }

    // Engine 35c (v3.3.8): AVX2 Uniform-Tile Check (0x1433D6CD0)
    if (install_sym_hook(g_uniform_tile_hook, base, "PWOffscreen::UniformTileCheck", reinterpret_cast<void*>(&detour_uniform_tile_check), kRvaUniformTileCheck, kPrologueUniformTileCheck, sizeof(kPrologueUniformTileCheck))) {
        g_orig_uniform_tile = reinterpret_cast<UniformTileCheckFn>(g_uniform_tile_hook.trampoline());
        ++active;
        log_init("[CSP-Turbo v3.3.8] Engine 35c ACTIVE: AVX2 Uniform-Tile Check (0x1433D6CD0).");
    } else {
        log_init("[CSP-Turbo v3.3.8] Engine 35c SKIPPED: prologue mismatch.");
    }

    // Engine 34b (v3.4.0): Fast Bit-Exact Area-Average Resampler (atomic helper gate)
    if (g_sym_table.require_engine("Engine 34b (AreaBoxResample)",
            {"PWOffscreen::AreaBoxResample"},
            {"Resample::ReadRightCol", "Resample::ReadBotRow", "PWOffscreen::GetTileW", "PWOffscreen::GetTileH",
             "TileAcc::Ctor", "TileAcc::Dtor", "TileAcc::LockRect", "TileAcc::Seek", "TileAcc::GetRgbPtr", "TileAcc::GetInfo"},
            {}, {}, {}, is_hot_reload ? nullptr : &log_init) &&
        install_sym_hook(g_area_resample_hook, base, "PWOffscreen::AreaBoxResample", reinterpret_cast<void*>(&detour_area_box_resample), kRvaAreaBoxResample, kPrologueAreaBoxResample, sizeof(kPrologueAreaBoxResample))) {
        g_orig_area_resample = reinterpret_cast<AreaBoxResampleFn>(g_area_resample_hook.trampoline());
        ++active;
        log_init("[CSP-Turbo v3.4.0] Engine 34b ACTIVE: Fast Area-Average Resampler (0x1433E3970).");
    } else {
        log_init("[CSP-Turbo v3.4.0] Engine 34b SKIPPED: prologue mismatch.");
    }

    // Engine 34c (v3.4.2): Fast Bit-Exact 8-bit Bilinear Alpha+Color Resampler (atomic helper gate)
    if (g_sym_table.require_engine("Engine 34c (BilinearResample)",
            {"PWOffscreen::BilinearResample"},
            {"Resample::ReadRightCol", "Resample::ReadBotRow", "PWOffscreen::GetTileW", "PWOffscreen::GetTileH",
             "TileAcc::Ctor", "TileAcc::Dtor", "TileAcc::LockRect", "TileAcc::Seek", "TileAcc::GetRgbPtr", "TileAcc::GetInfo"},
            {}, {}, {}, is_hot_reload ? nullptr : &log_init) &&
        install_sym_hook(g_bilinear_resample_hook, base, "PWOffscreen::BilinearResample", reinterpret_cast<void*>(&detour_bilinear_resample), kRvaBilinearResample, kPrologueBilinearResample, sizeof(kPrologueBilinearResample))) {
        g_orig_bilinear_resample = reinterpret_cast<BilinearResampleFn>(g_bilinear_resample_hook.trampoline());
        ++active;
        log_init("[CSP-Turbo v3.4.2] Engine 34c ACTIVE: Fast Bit-Exact Bilinear Resampler (0x1433E1860).");
    } else {
        log_init("[CSP-Turbo v3.4.2] Engine 34c SKIPPED: prologue mismatch.");
    }

    // Engine 81 (v1.0.1, Experimental): Bit-Exact AVX2 8-bit Bicubic Resampler (0x143472C60)
    if (g_sym_table.require_engine("Engine 81 (BicubicResample)",
            {"PWOffscreen::BicubicResample"},
            {"Resample::ReadRightCol", "Resample::ReadBotRow", "TileAcc::Seek", "TileIter::CtorRect", "TileIter::Next"},
            {}, {}, {}, is_hot_reload ? nullptr : &log_init) &&
        install_sym_hook(g_bicubic_resample_hook, base, "PWOffscreen::BicubicResample", reinterpret_cast<void*>(&detour_bicubic_resample), kRvaBicubicResample, kPrologueBicubicResample, sizeof(kPrologueBicubicResample))) {
        g_orig_bicubic_resample = reinterpret_cast<BicubicResampleFn>(g_bicubic_resample_hook.trampoline());
        ++active;
        if (!is_hot_reload) {
            log_init("[CSP-Turbo v1.0.1] Engine 81 ACTIVE (Experimental): Bit-Exact AVX2 Bicubic Resampler (0x143472C60).");
        }
    } else if (!is_hot_reload) {
        log_init("[CSP-Turbo v1.0.1] Engine 81 SKIPPED: prologue mismatch.");
    }

    // Engine 81b (v1.0.1, Experimental): Zero-Copy Multi-Core PWOffscreen::ResampleRect (0x143474E60)
    if (g_sym_table.require_engine("Engine 81b (ResampleRect)",
            {"PWOffscreen::ResampleRect"},
            {"TileAcc::LockRect", "TileAcc::Seek", "TileIter::CtorRect", "TileIter::Next", "TileEntry::LockRead", "TileEntry::UnlockRead"},
            {}, {}, {}, is_hot_reload ? nullptr : &log_init) &&
        install_sym_hook(g_resample_rect_hook, base, "PWOffscreen::ResampleRect", reinterpret_cast<void*>(&detour_resample_rect), kRvaResampleRect, kPrologueResampleRect, sizeof(kPrologueResampleRect))) {
        g_orig_resample_rect = reinterpret_cast<ResampleRectFn>(g_resample_rect_hook.trampoline());
        ++active;
        if (!is_hot_reload) {
            log_init("[CSP-Turbo v1.0.1] Engine 81b ACTIVE (Experimental): Multi-Core Zero-Copy Bicubic ResampleRect (0x143474E60).");
        }
    } else if (!is_hot_reload) {
        log_init("[CSP-Turbo v1.0.1] Engine 81b SKIPPED: prologue mismatch.");
    }

    // Engine 37 (v3.4.2): O(1) SQLite Schema (Table, Column) Pair Hash Cache (0x143418360)
    if (install_sym_hook(g_sql_schema_pair_hook, base, "SQLite::SchemaPairFind", reinterpret_cast<void*>(&detour_sql_schema_pair_find), kRvaSqlSchemaPairFind, kPrologueSqlSchemaPairFind, sizeof(kPrologueSqlSchemaPairFind))) {
        g_orig_sql_schema_pair = reinterpret_cast<SqlSchemaPairFindFn>(g_sql_schema_pair_hook.trampoline());
        ++active;
        log_init("[CSP-Turbo v3.4.2] Engine 37 ACTIVE: O(1) SQLite Schema Pair Hash Cache (0x143418360).");
    } else {
        log_init("[CSP-Turbo v3.4.2] Engine 37 SKIPPED: prologue mismatch.");
    }

    // Engine 35d (v3.4.0): Lock-Free UIWidget::IsTreeVisible (0x1419CFD90)
    if (install_sym_hook(g_ui_widget_vis_hook, base, "UIWidget::IsTreeVisible", reinterpret_cast<void*>(&detour_ui_widget_tree_visible), kRvaUIWidgetTreeVisible, kPrologueUIWidgetTreeVisible, sizeof(kPrologueUIWidgetTreeVisible))) {
        g_orig_ui_widget_vis = reinterpret_cast<UIWidgetTreeVisibleFn>(g_ui_widget_vis_hook.trampoline());
        ++active;
        log_init("[CSP-Turbo v3.4.0] Engine 35d ACTIVE: Lock-Free UIWidget::IsTreeVisible (0x1419CFD90).");
    } else {
        log_init("[CSP-Turbo v3.4.0] Engine 35d SKIPPED: prologue mismatch.");
    }

    // Engine 15v7 (v3.4.0): Timeline Frame Trackers for 3D-Layer Composite Tile Caching (0x143064180 + 0x14202ACF0)
    timeline_3d_state().init(base);
    timeline_3d_state().set_timeline_resolver(&resolve_live_timeline_ptr_seh);
    if (void* live_tl = resolve_live_timeline_ptr_seh()) {
        timeline_3d_state().set_active_timeline(live_tl);
    }
    if (install_sym_hook(g_timeline_emit_frame_hook, base, "PWTimeLinePlayer::EmitFrame", reinterpret_cast<void*>(&detour_timeline_emit_frame), kRvaTimelineEmitFrame, kPrologueTimelineEmitFrame, sizeof(kPrologueTimelineEmitFrame))) {
        g_orig_timeline_emit_frame = reinterpret_cast<TimelineEmitFrameFn>(g_timeline_emit_frame_hook.trampoline());
        ++active;
        log_init("[CSP-Turbo v3.4.0] Engine 15v7a ACTIVE: Timeline Playback Frame Tracker (0x143064180).");
    } else {
        log_init("[CSP-Turbo v3.4.0] Engine 15v7a SKIPPED: prologue mismatch.");
    }
    if (install_sym_hook(g_timeline_set_frame_hook, base, "PWTimeLine::SetFrame",
                         reinterpret_cast<void*>(&detour_timeline_set_frame),
                         kRvaTimelineSetFrame, kPrologueTimelineSetFrame, sizeof(kPrologueTimelineSetFrame))) {
        ++active;
        log_init("[CSP-Turbo v3.7.1] Engine 15v8b ACTIVE: Timeline Scrub Frame Tracker.");
    } else {
        log_init("[CSP-Turbo v3.7.1] Engine 15v8b SKIPPED: prologue mismatch.");
    }
    if (install_sym_hook(g_timeline_get_frame_hook, base, "PWTimeLine::GetFrame",
                         reinterpret_cast<void*>(&detour_timeline_get_frame),
                         kRvaTimelineGetFrame, kPrologueTimelineGetFrame, sizeof(kPrologueTimelineGetFrame))) {
        ++active;
        log_init("[CSP-Turbo v3.7.1] Engine 15v8c ACTIVE: Timeline Current-Frame Read Capture.");
    } else {
        log_init("[CSP-Turbo v3.7.1] Engine 15v8c SKIPPED: prologue mismatch.");
    }

    // Engine 36: Tool Property UI Rebuild Burst Coalescer (CSP 5.2.1.0 @ 0x11CA490 & 0x11AC6E0)
    {
        const bool ok_uv = install_sym_hook(g_update_toolprop_hook, base, "UpdateToolPropView", reinterpret_cast<void*>(&detour_update_tool_prop_view),
                                            kRvaUpdateToolPropView, kPrologueUpdateToolPropView, sizeof(kPrologueUpdateToolPropView));
        const bool ok_ro = install_sym_hook(g_rebuild_toolopt_hook, base, "RebuildToolOptCtrls", reinterpret_cast<void*>(&detour_rebuild_tool_opt_ctrls),
                                            kRvaRebuildToolOptCtrls, kPrologueRebuildToolOptCtrls, sizeof(kPrologueRebuildToolOptCtrls));
        if (ok_uv && ok_ro) {
            g_orig_update_toolprop = reinterpret_cast<UpdateToolPropViewFn>(g_update_toolprop_hook.trampoline());
            g_orig_rebuild_toolopt = reinterpret_cast<RebuildToolOptCtrlsFn>(g_rebuild_toolopt_hook.trampoline());
            ++active;
            log_init("[CSP-Turbo v3.7.1] Engine 36 ACTIVE: Tool Property Rebuild Burst Coalescer.");
        } else {
            if (ok_uv) g_update_toolprop_hook.uninstall();
            if (ok_ro) g_rebuild_toolopt_hook.uninstall();
            log_init("[CSP-Turbo v3.7.1] Engine 36 SKIPPED: prologue mismatch.");
        }
    }

    // Engine 38 + Engine 51 (v3.7.2): 3D Macro-Tile GPU FBO Batching + 3D Tile Cache (CSP 5.2.1.0)
    if (g_sym_table.require_engine("Engine 38/51 (3D Macro-Tile + 3D Tile Cache)",
            {"Render3DToOffscreen", "Render3DPreview", "TileIterator::Init"},
            {"PWOffscreen::GetW", "PWOffscreen::GetH", "PWOffscreen::GetTileW", "PWOffscreen::GetTileH",
             "PWOffscreen::IsTileValid", "PWOffscreen::MarkTilesValid", "TileEntry::Invalidate",
             "TileAcc::Ctor", "TileAcc::Dtor", "TileAcc::LockRect", "TileAcc::Seek",
             "TileAcc::GetRgbPtr", "TileAcc::GetRgbStride", "TileAcc::GetRgbBpp",
             "TileAcc::GetAlphaPtr", "TileAcc::GetAlphaStride", "TileAcc::GetAlphaBpp"},
            {},
            {"PWLayer.parent_px", "PWLayer.parent_ctrl"},
            {},
            is_hot_reload ? nullptr : &log_init))
    {
        const bool ok_r3d  = install_sym_hook(g_render3d_offscreen_hook, base, "Render3DToOffscreen", reinterpret_cast<void*>(&detour_render3d_to_offscreen), kRvaRender3DToOffscreen, kPrologueRender3DToOffscreen, sizeof(kPrologueRender3DToOffscreen));
        const bool ok_prev = install_sym_hook(g_render3d_preview_hook, base, "Render3DPreview", reinterpret_cast<void*>(&detour_render3d_preview), kRvaRender3DPreview, kPrologueRender3DPreview, sizeof(kPrologueRender3DPreview));
        const bool ok_iter = install_sym_hook(g_tile_iter_init_hook, base, "TileIterator::Init", reinterpret_cast<void*>(&detour_tile_iter_init), kRvaTileIteratorInit, kPrologueTileIteratorInit, sizeof(kPrologueTileIteratorInit));
        if (ok_r3d && ok_prev && ok_iter) {
            g_orig_render3d_offscreen = reinterpret_cast<Render3DToOffscreenFn>(g_render3d_offscreen_hook.trampoline());
            g_orig_render3d_preview   = reinterpret_cast<Render3DPreviewFn>(g_render3d_preview_hook.trampoline());
            g_orig_tile_iter_init     = reinterpret_cast<TileIteratorInitFn>(g_tile_iter_init_hook.trampoline());
            ++active;
            log_init("[CSP-Turbo v3.7.2] Engine 38 + Engine 51 ACTIVE: 3D Macro-Tile GPU FBO Batching + 3D Tile Cache.");
        } else {
            if (ok_r3d)  g_render3d_offscreen_hook.uninstall();
            if (ok_prev) g_render3d_preview_hook.uninstall();
            if (ok_iter) g_tile_iter_init_hook.uninstall();
            log_init("[CSP-Turbo v3.7.2] Engine 38/51 SKIPPED: prologue mismatch.");
        }
    }

    // Feature 5 (v3.4.1 / v3.7.0 / Issue #115): Native CSP Dockable Palette + Stock-Safe Workspace Load/Save
    // Installed on BOTH Gen 0 and hot-reload (palettes register on Gen 0 only; workspace sanitization runs on all gens).
    if (g_sym_table.require_engine("Feature 5 (CSP Turbo Panel)",
            {"URApp::ApplyWorkspace", "URApp::SaveDockPlacementBlob"},
            {"DockWindowManager::RegisterPalette", "PWView::Create", "PWView::GetRootView",
             "PWView::GetLocalRect", "PWView::ConvertToWindow", "PWView::IsTreeVisible",
             "PWString::CtorAscii", "PWString::Dtor", "SharedPtr::Dtor", "EvtId::Register", "EvtId::Get",
             "PWData::CtorDefault", "PWData::Dtor", "PWData::Clear", "PWData::Append"},
            {},
            {"URApp.dock_mgr", "URApp.menu_mgr_ptr", "URApp.menu_mgr_ctrl", "PWSash.win_px", "PWSash.win_ctrl"},
            {"PWView"},
            is_hot_reload ? nullptr : &log_init) &&
        install_sym_hook(g_apply_workspace_hook, base, "URApp::ApplyWorkspace", reinterpret_cast<void*>(&detour_apply_workspace), kRvaApplyWorkspace, kPrologueApplyWorkspace, sizeof(kPrologueApplyWorkspace))) {
        g_orig_apply_workspace = reinterpret_cast<ApplyWorkspaceFn>(g_apply_workspace_hook.trampoline());
        if (install_sym_hook(g_save_dock_placement_hook, base, "URApp::SaveDockPlacementBlob",
                reinterpret_cast<void*>(&detour_save_dock_placement_blob),
                kRvaSaveDockPlacementBlob, kPrologueSaveDockPlacementBlob, sizeof(kPrologueSaveDockPlacementBlob))) {
            g_orig_save_dock_placement = reinterpret_cast<SaveDockPlacementFn>(g_save_dock_placement_hook.trampoline());
        }
        ++active;
        if (!is_hot_reload) {
            log_init("[CSP-Turbo v3.5.0] Feature 5 ACTIVE: Native CSP Dockable Palette + Stock-Safe Workspace Load/Save (0x33D440 / 0x3DFC30).");
        }
    } else if (!is_hot_reload) {
        log_init("[CSP-Turbo v3.5.0] Feature 5 SKIPPED: prologue mismatch.");
    }

    // Feature 6: Smooth Viewport Zoom & Rotate (165Hz Monitor-Matched, CSP 5.2.1.0 atomic helper gate)
    if (g_sym_table.require_engine("Feature 6 (Smooth Viewport)",
            {"CanvasView::SetZoomCore", "CanvasView::SetRotationCore", "CanvasView::GetScale"},
            {"CanvasView::GetScale", "CanvasView::GetRotation"}, {}, {}, {},
            is_hot_reload ? nullptr : &log_init))
    {
        const bool ok_z = install_sym_hook(g_canvas_set_zoom_hook, base, "CanvasView::SetZoomCore", reinterpret_cast<void*>(&detour_canvas_set_zoom),
                                           kRvaCanvasSetZoomCore, kPrologueCanvasSetZoomCore, sizeof(kPrologueCanvasSetZoomCore));
        const bool ok_r = install_sym_hook(g_canvas_set_rot_hook, base, "CanvasView::SetRotationCore", reinterpret_cast<void*>(&detour_canvas_set_rot),
                                           kRvaCanvasSetRotationCore, kPrologueCanvasSetRotationCore, sizeof(kPrologueCanvasSetRotationCore));
        if (ok_z && ok_r) {
            g_orig_canvas_set_zoom = reinterpret_cast<CanvasSetZoomCoreFn>(g_canvas_set_zoom_hook.trampoline());
            g_orig_canvas_set_rot  = reinterpret_cast<CanvasSetRotationCoreFn>(g_canvas_set_rot_hook.trampoline());
            if (install_sym_hook(g_canvas_get_scale_hook, base, "CanvasView::GetScale", reinterpret_cast<void*>(&detour_canvas_get_scale),
                                 kRvaCanvasGetScale, kPrologueCanvasGetScale, sizeof(kPrologueCanvasGetScale))) {
                g_orig_canvas_get_scale = reinterpret_cast<CanvasGetScaleFn>(g_canvas_get_scale_hook.trampoline());
            }
            ++active;
            char sv_msg[256]{};
            std::snprintf(sv_msg, sizeof(sv_msg),
                "[CSP-Turbo v3.7.1] Feature 6 ACTIVE: Smooth Viewport Zoom & Rotate (%u Hz monitor-matched).",
                g_smooth_viewport.refresh_hz());
            log_init(sv_msg);
        } else {
            if (ok_z) g_canvas_set_zoom_hook.uninstall();
            if (ok_r) g_canvas_set_rot_hook.uninstall();
            log_init("[CSP-Turbo v3.7.1] Feature 6 SKIPPED: prologue mismatch.");
        }
    }

    // Feature 7: Rotate Canvas From Center of Mouse Drag Start (CSP 5.2.1.0 atomic helper gate + RIP-rel @ 11)
    if (g_sym_table.require_engine("Feature 7 (Rotate From Drag Center)",
            {"RotateTool::MouseDown", "RotateTool::MouseDrag"},
            {"CanvasView::GetRotation", "CanvasView::SetRotAtPivot", "CanvasView::ViewToCanvas",
             "CanvasView::CanvasToView", "CanvasView::ScrollBy"}, {}, {}, {},
            is_hot_reload ? nullptr : &log_init))
    {
        const bool ok_d = install_sym_hook_rip(g_rotate_tool_down_hook, base, "RotateTool::MouseDown", reinterpret_cast<void*>(&detour_rotate_tool_down), 11,
                                               kRvaRotateToolMouseDown, kPrologueRotateToolMouseDown, sizeof(kPrologueRotateToolMouseDown));
        const bool ok_m = install_sym_hook(g_rotate_tool_drag_hook, base, "RotateTool::MouseDrag", reinterpret_cast<void*>(&detour_rotate_tool_drag),
                                           kRvaRotateToolMouseDrag, kPrologueRotateToolMouseDrag, sizeof(kPrologueRotateToolMouseDrag));
        if (ok_d && ok_m) {
            g_orig_rotate_tool_down = reinterpret_cast<RotateToolMouseDownFn>(g_rotate_tool_down_hook.trampoline());
            g_orig_rotate_tool_drag = reinterpret_cast<RotateToolMouseDragFn>(g_rotate_tool_drag_hook.trampoline());
            ++active;
            log_init("[CSP-Turbo v3.7.1] Feature 7 ACTIVE: Rotate From Center of Mouse Drag Start.");
        } else {
            if (ok_d) g_rotate_tool_down_hook.uninstall();
            if (ok_m) g_rotate_tool_drag_hook.uninstall();
            log_init("[CSP-Turbo v3.7.1] Feature 7 SKIPPED: prologue mismatch.");
        }
    }

    // Engines 39-42 (v3.5.1): Multi-Core Canvas Zoom/Pan (ClearRect/CompositeRect/FillRect) + Fast Tile-Coherent Overlay DrawPixel
    if (install_sym_hook(g_pwoff_clear_rect_hook, base, "PWOffscreen::ClearRect", reinterpret_cast<void*>(&detour_pwoff_clear_rect), kRvaPWOffClearRect, kProloguePWOffClearRect, sizeof(kProloguePWOffClearRect))) {
        g_orig_pwoff_clear_rect = reinterpret_cast<PWOffClearRectFn>(g_pwoff_clear_rect_hook.trampoline());
        ++active;
        log_init("[CSP-Turbo v3.5.1] Engine 39 ACTIVE: Parallel Disjoint-Band PWOffscreen::ClearRect (0x1433CE280).");
    } else {
        log_init("[CSP-Turbo v3.5.1] Engine 39 SKIPPED: prologue mismatch.");
    }
    if (g_sym_table.require_engine("Engine 40 (DrawOverlayPixel)",
            {"DrawOverlayPixel"}, {"TileAcc::Seek"}, {}, {}, {},
            is_hot_reload ? nullptr : &log_init) &&
        install_sym_hook(g_draw_overlay_px_hook, base, "DrawOverlayPixel", reinterpret_cast<void*>(&detour_draw_overlay_pixel),
                         kRvaDrawOverlayPixel, kPrologueDrawOverlayPixel, sizeof(kPrologueDrawOverlayPixel))) {
        g_orig_draw_overlay_px = reinterpret_cast<DrawOverlayPixelFn>(g_draw_overlay_px_hook.trampoline());
        ++active;
        log_init("[CSP-Turbo v3.7.1] Engine 40 ACTIVE: Fast Tile-Coherent Overlay DrawPixel.");
    } else {
        log_init("[CSP-Turbo v3.7.1] Engine 40 SKIPPED: prologue mismatch.");
    }
    if (install_sym_hook(g_pwoff_comp_rect_hook, base, "PWOffscreen::CompositeRect", reinterpret_cast<void*>(&detour_pwoff_composite_rect), kRvaPWOffCompositeRect, kProloguePWOffCompositeRect, sizeof(kProloguePWOffCompositeRect))) {
        g_orig_pwoff_comp_rect = reinterpret_cast<PWOffCompositeRectFn>(g_pwoff_comp_rect_hook.trampoline());
        ++active;
        log_init("[CSP-Turbo v3.5.1] Engine 41 ACTIVE: Parallel Disjoint-Band PWOffscreen::CompositeRect (0x1433CEEF0).");
    } else {
        log_init("[CSP-Turbo v3.5.1] Engine 41 SKIPPED: prologue mismatch.");
    }
    if (install_sym_hook(g_pwoff_fill_rect_hook, base, "PWOffscreen::FillRect", reinterpret_cast<void*>(&detour_pwoff_fill_rect), kRvaPWOffFillRect, kProloguePWOffFillRect, sizeof(kProloguePWOffFillRect))) {
        g_orig_pwoff_fill_rect = reinterpret_cast<PWOffFillRectFn>(g_pwoff_fill_rect_hook.trampoline());
        ++active;
        log_init("[CSP-Turbo v3.5.1] Engine 42 ACTIVE: Parallel Disjoint-Band PWOffscreen::FillRect (0x1433D5160).");
    } else {
        log_init("[CSP-Turbo v3.5.1] Engine 42 SKIPPED: prologue mismatch.");
    }
    // Engines 43-45 (v3.5.2 / v3.7.1): Cached-Vtable PropBag::GetInt32 + Parallel CopyRectSimple + Inline Tile-Coherent DrawLine
    if (install_sym_hook(g_prop_bag_int_hook, base, "PropBag::GetInt32",
                         reinterpret_cast<void*>(&detour_prop_bag_get_int32),
                         kRvaPropBagGetInt32, kProloguePropBagGetInt32, sizeof(kProloguePropBagGetInt32))) {
        g_orig_prop_bag_int = reinterpret_cast<PropBagGetInt32Fn>(g_prop_bag_int_hook.trampoline());
        ++active;
        log_init("[CSP-Turbo v3.7.1] Engine 43 ACTIVE: Cached-Vtable PropertyBag::GetInt32.");
    } else {
        log_init("[CSP-Turbo v3.7.1] Engine 43 SKIPPED: prologue mismatch.");
    }
    if (install_sym_hook(g_pwoff_copy_rect_hook, base, "PWOffscreen::CopyRectSimple", reinterpret_cast<void*>(&detour_pwoff_copy_rect_simple), kRvaPWOffCopyRectSimple, kProloguePWOffCopyRectSimple, sizeof(kProloguePWOffCopyRectSimple))) {
        g_orig_pwoff_copy_rect = reinterpret_cast<PWOffCopyRectSimpleFn>(g_pwoff_copy_rect_hook.trampoline());
        ++active;
        log_init("[CSP-Turbo v3.5.2] Engine 44 ACTIVE: Parallel Disjoint-Band PWOffscreen::CopyRectSimple (0x1433D07C0).");
    } else {
        log_init("[CSP-Turbo v3.5.2] Engine 44 SKIPPED: prologue mismatch.");
    }
    if (g_sym_table.require_engine("Engine 45v2 (DrawOverlayLine)",
            {"DrawOverlayLine"}, {"TileAcc::Seek", "Overlay::ClipLine"}, {}, {}, {},
            is_hot_reload ? nullptr : &log_init) &&
        install_sym_hook(g_draw_overlay_line_hook, base, "DrawOverlayLine", reinterpret_cast<void*>(&detour_draw_overlay_line),
                         kRvaDrawOverlayLine, kPrologueDrawOverlayLine, sizeof(kPrologueDrawOverlayLine))) {
        g_orig_draw_overlay_line = reinterpret_cast<DrawOverlayLineFn>(g_draw_overlay_line_hook.trampoline());
        ++active;
        log_init("[CSP-Turbo v3.7.1] Engine 45v2 ACTIVE: Zero-Call Register-Cached Overlay DrawLine.");
    } else {
        log_init("[CSP-Turbo v3.7.1] Engine 45v2 SKIPPED: prologue mismatch.");
    }
    if (g_sym_table.require_engine("Engine 46 (DrawOverlayIntLine)",
            {"DrawOverlayIntLine"}, {"TileAcc::Seek", "Overlay::ClipLine"}, {}, {}, {},
            is_hot_reload ? nullptr : &log_init) &&
        install_sym_hook(g_draw_overlay_int_line_hook, base, "DrawOverlayIntLine", reinterpret_cast<void*>(&detour_draw_overlay_int_line),
                         kRvaDrawOverlayIntLine, kPrologueDrawOverlayIntLine, sizeof(kPrologueDrawOverlayIntLine))) {
        g_orig_draw_overlay_int_line = reinterpret_cast<DrawOverlayIntLineFn>(g_draw_overlay_int_line_hook.trampoline());
        ++active;
        log_init("[CSP-Turbo v3.7.1] Engine 46 ACTIVE: Register-Cached Inline Overlay DrawIntLine.");
    } else {
        log_init("[CSP-Turbo v3.7.1] Engine 46 SKIPPED: prologue mismatch.");
    }
    // Engine 48 (v3.5.8): Bit-Exact AVX2 FillTileSubRect (0x14341B6E0) & FillTileFull (0x14341BFB0)
    {
        const bool ok_sub  = install_sym_hook(g_fill_tile_subrect_hook, base, "FillTileSubRect", reinterpret_cast<void*>(&detour_fill_tile_subrect), kRvaFillTileSubRect, kPrologueFillTileSubRect, sizeof(kPrologueFillTileSubRect));
        const bool ok_full = install_sym_hook(g_fill_tile_full_hook, base, "FillTileFull", reinterpret_cast<void*>(&detour_fill_tile_full), kRvaFillTileFull, kPrologueFillTileFull, sizeof(kPrologueFillTileFull));
        if (ok_sub)  g_orig_fill_tile_subrect = reinterpret_cast<FillTileSubRectFn>(g_fill_tile_subrect_hook.trampoline());
        if (ok_full) g_orig_fill_tile_full    = reinterpret_cast<FillTileFullFn>(g_fill_tile_full_hook.trampoline());
        if (ok_sub && ok_full) {
            ++active;
            if (!is_hot_reload) {
                log_init("[CSP-Turbo v3.5.8] Engine 48 ACTIVE: Bit-Exact AVX2 FillTileSubRect + FillTileFull (0x14341B6E0 / 0x14341BFB0).");
            }
        } else {
            log_init("[CSP-Turbo v3.5.8] Engine 48 PARTIAL/SKIPPED: prologue mismatch.");
        }
    }
    // Engine 57 (v3.5.43, Experimental): Byte-for-Byte Identical .clip Save Turbo (PWZLib::DeflateCore @ 0x143415F20)
    g_clip_save_turbo.init();
    if (install_sym_hook(g_pwzlib_deflate_hook, base, "PWZLib::DeflateCore", reinterpret_cast<void*>(&detour_pwzlib_deflate_core), kRvaPWZLibDeflateCore, kProloguePWZLibDeflateCore, sizeof(kProloguePWZLibDeflateCore))) {
        g_orig_pwzlib_deflate = reinterpret_cast<PWZLibDeflateCoreFn>(g_pwzlib_deflate_hook.trampoline());
        ++active;
        if (!is_hot_reload) {
            log_init("[CSP-Turbo v3.5.43] Engine 57 ACTIVE: Byte-for-Byte Identical .clip Save Turbo (PWZLib::DeflateCore @ 0x143415F20).");
        }
    } else {
        log_init("[CSP-Turbo v3.5.43] Engine 57 SKIPPED: prologue mismatch.");
    }

    // Engine 38v2 (v3.7.2): Bulletproof C3DReadbackMgr::Begin (CSP 5.2.1.0 @ 0x26C41F0) auto-grow guard
    if (g_sym_table.require_engine("Engine 38v2 (3D Readback Auto-Grow)",
            {"C3DReadbackMgr::Begin"},
            {"C3DReadbackMgr::InitMgr", "C3DReadbackMgr::ResetMgr"},
            {"C3DReadbackMgr::Global"}, {}, {},
            is_hot_reload ? nullptr : &log_init) &&
        install_sym_hook(g_3d_readback_begin_hook, base, "C3DReadbackMgr::Begin",
                         reinterpret_cast<void*>(&detour_3d_readback_begin),
                         kRvaReadbackMgrBegin, kPrologueReadbackMgrBegin, sizeof(kPrologueReadbackMgrBegin))) {
        g_orig_3d_readback_begin = reinterpret_cast<MacroTile3DRenderer::ReadbackMgrBeginFn>(g_3d_readback_begin_hook.trampoline());
        ++active;
        log_init("[CSP-Turbo v3.7.2] Engine 38v2 ACTIVE: Bulletproof C3DReadbackMgr::Begin Auto-Grow Guard (0x26C41F0).");
    } else {
        log_init("[CSP-Turbo v3.7.2] Engine 38v2 SKIPPED: prologue/symbol mismatch.");
    }
    // Engine 38v4 (v3.7.2): Dynamic OpenGL FBO Resize hooks (CSP 5.2.1.0 @ 0x45A8DD0 Main / 0x45AAAD0 Simple)
    {
        const bool ok_m = install_sym_hook(g_3d_resize_fbo_main_hook, base, "Resize3DFboMain",
                                           reinterpret_cast<void*>(&detour_3d_resize_fbo_main),
                                           kRva3DResizeFboMain, kPrologue3DResizeFboMain, sizeof(kPrologue3DResizeFboMain));
        const bool ok_s = install_sym_hook(g_3d_resize_fbo_simple_hook, base, "Resize3DFboSimple",
                                           reinterpret_cast<void*>(&detour_3d_resize_fbo_simple),
                                           kRva3DResizeFboSimple, kPrologue3DResizeFboSimple, sizeof(kPrologue3DResizeFboSimple));
        if (ok_m && ok_s) {
            g_orig_3d_resize_fbo_main   = reinterpret_cast<MacroTile3DRenderer::Resize3DFboFn>(g_3d_resize_fbo_main_hook.trampoline());
            g_orig_3d_resize_fbo_simple = reinterpret_cast<MacroTile3DRenderer::Resize3DFboFn>(g_3d_resize_fbo_simple_hook.trampoline());
            ++active;
            log_init("[CSP-Turbo v3.7.2] Engine 38v4 ACTIVE: Dynamic GPU FBO Resize (0x45A8DD0 / 0x45AAAD0).");
        } else {
            if (ok_m) g_3d_resize_fbo_main_hook.uninstall();
            if (ok_s) g_3d_resize_fbo_simple_hook.uninstall();
            log_init("[CSP-Turbo v3.7.2] Engine 38v4 SKIPPED: prologue mismatch.");
        }
    }
    // Engine 49: Non-Temporal AVX2 TileSlabBlock::LockSlot (CSP 5.2.1.0 @ 0x34EBCD0)
    if (install_sym_hook(g_tile_slab_lock_slot_hook, base, "TileSlabBlock::LockSlot",
            reinterpret_cast<void*>(&detour_tile_slab_lock_slot),
            kRvaTileSlabLockSlot, kPrologueTileSlabLockSlot, sizeof(kPrologueTileSlabLockSlot))) {
        g_orig_tile_slab_lock_slot = reinterpret_cast<TileSlabLockSlotFn>(g_tile_slab_lock_slot_hook.trampoline());
        ++active;
        log_init("[CSP-Turbo v3.7.1] Engine 49 ACTIVE: Non-Temporal AVX2 TileSlabBlock::LockSlot.");
    } else {
        log_init("[CSP-Turbo v3.7.1] Engine 49 SKIPPED: prologue mismatch.");
    }
    // Engine 81 (v3.7.46): Coalesced Contiguous-Run SWP_0 TileSlab::SwapIn & SwapOut (0x34EBEC0 / 0x34EC180)
    if (install_sym_hook(g_tile_slab_swap_in_hook, base, "TileSlab::SwapIn",
            reinterpret_cast<void*>(&detour_tile_slab_swap_in),
            kRvaTileSlabSwapIn, kPrologueTileSlabSwapIn, sizeof(kPrologueTileSlabSwapIn))) {
        g_orig_tile_slab_swap_in = reinterpret_cast<TileSlabSwapIoFn>(g_tile_slab_swap_in_hook.trampoline());
        ++active;
        if (!is_hot_reload) {
            log_init("[CSP-Turbo v3.7.46] Engine 81a ACTIVE: Coalesced SWP_0 TileSlab::SwapIn (0x34EBEC0).");
        }
    } else {
        log_init("[CSP-Turbo v3.7.46] Engine 81a SKIPPED: prologue mismatch.");
    }
    if (install_sym_hook(g_tile_slab_swap_out_hook, base, "TileSlab::SwapOut",
            reinterpret_cast<void*>(&detour_tile_slab_swap_out),
            kRvaTileSlabSwapOut, kPrologueTileSlabSwapOut, sizeof(kPrologueTileSlabSwapOut))) {
        g_orig_tile_slab_swap_out = reinterpret_cast<TileSlabSwapIoFn>(g_tile_slab_swap_out_hook.trampoline());
        ++active;
        if (!is_hot_reload) {
            log_init("[CSP-Turbo v3.7.46] Engine 81b ACTIVE: Coalesced SWP_0 TileSlab::SwapOut (0x34EC180).");
        }
    } else {
        log_init("[CSP-Turbo v3.7.46] Engine 81b SKIPPED: prologue mismatch.");
    }
    // Engine 82 (v3.7.46): Playback Pre-Cache Frame Hook (CanvasView::RenderPreCacheFrame @ 0x2AE5D80)
    if (install_sym_hook(g_render_precache_frame_hook, base, "CanvasView::RenderPreCacheFrame",
            reinterpret_cast<void*>(&detour_render_precache_frame),
            kRvaRenderPreCacheFrame, kPrologueRenderPreCacheFrame, sizeof(kPrologueRenderPreCacheFrame))) {
        g_orig_render_precache_frame = reinterpret_cast<RenderPreCacheFrameFn>(g_render_precache_frame_hook.trampoline());
        ++active;
        if (!is_hot_reload) {
            log_init("[CSP-Turbo v3.7.46] Engine 82 ACTIVE: Per-Tile Render Pre-Cache Hook (0x2AE5D80).");
        }
    } else {
        log_init("[CSP-Turbo v3.7.46] Engine 82 SKIPPED: prologue mismatch.");
    }
    // Engine 82b: Pre-Cache Clear & Zero-Copy LoadPreCachedFrame + PlayMgr Start/Stop/PlayStartCmd hooks
    if (install_sym_hook(g_clear_precache_hook, base, "CanvasViewRenderer::ClearPreCache",
            reinterpret_cast<void*>(&detour_clear_precache),
            kRvaClearPreCache, kPrologueClearPreCache, sizeof(kPrologueClearPreCache))) {
        g_orig_clear_precache = reinterpret_cast<ClearPreCacheFn>(g_clear_precache_hook.trampoline());
        ++active;
    }
    if (install_sym_hook(g_load_precached_frame_hook, base, "CanvasViewRenderer::LoadPreCachedFrame",
            reinterpret_cast<void*>(&detour_load_precached_frame),
            kRvaLoadPreCachedFrame, kPrologueLoadPreCachedFrame, sizeof(kPrologueLoadPreCachedFrame))) {
        g_orig_load_precached_frame = reinterpret_cast<LoadPreCachedFrameFn>(g_load_precached_frame_hook.trampoline());
        ++active;
    }
    if (install_sym_hook(g_play_mgr_start_hook, base, "PlayMgr::Start",
            reinterpret_cast<void*>(&detour_play_mgr_start),
            kRvaPlayMgrStart, kProloguePlayMgrStart, sizeof(kProloguePlayMgrStart))) {
        g_orig_play_mgr_start = reinterpret_cast<PlayMgrStartFn>(g_play_mgr_start_hook.trampoline());
        ++active;
    }
    if (install_sym_hook(g_play_mgr_stop_hook, base, "PlayMgr::Stop",
            reinterpret_cast<void*>(&detour_play_mgr_stop),
            kRvaPlayMgrStop, kProloguePlayMgrStop, sizeof(kProloguePlayMgrStop))) {
        g_orig_play_mgr_stop = reinterpret_cast<PlayMgrStopFn>(g_play_mgr_stop_hook.trampoline());
        ++active;
    }
    if (install_sym_hook(g_play_start_cmd_hook, base, "PlayMgr::PlayStartCmd",
            reinterpret_cast<void*>(&detour_play_start_cmd),
            kRvaPlayStartCmd, kProloguePlayStartCmd, sizeof(kProloguePlayStartCmd))) {
        g_orig_play_start_cmd = reinterpret_cast<PlayStartCmdFn>(g_play_start_cmd_hook.trampoline());
        ++active;
    }
    // Feature 15 (v3.8.4, Experimental): Command Bar Groups
    if (install_sym_hook(g_tb_place_buttons_hook, base, "URToolBarView::PlaceButtons",
            reinterpret_cast<void*>(&detour_tb_place_buttons),
            kRvaToolBarPlaceButtons, kPrologueToolBarPlaceButtons, sizeof(kPrologueToolBarPlaceButtons)) &&
        install_sym_hook(g_tb_notify_changed_hook, base, "URToolBarModel::NotifyChanged",
            reinterpret_cast<void*>(&detour_tb_notify_changed),
            kRvaToolBarNotifyChanged, kPrologueToolBarNotifyChanged, sizeof(kPrologueToolBarNotifyChanged)) &&
        install_sym_hook(g_tb_save_default_hook, base, "URToolBarModel::SaveDefault",
            reinterpret_cast<void*>(&detour_tb_save_default),
            kRvaToolBarSaveDefault, kPrologueToolBarSaveDefault, sizeof(kPrologueToolBarSaveDefault))) {
        g_orig_tb_place_buttons  = reinterpret_cast<ToolBarPlaceButtonsFn>(g_tb_place_buttons_hook.trampoline());
        g_orig_tb_notify_changed = reinterpret_cast<ToolBarModelNotifyChangedFn>(g_tb_notify_changed_hook.trampoline());
        g_orig_tb_save_default   = reinterpret_cast<ToolBarModelSaveDefaultFn>(g_tb_save_default_hook.trampoline());
        g_cmdbar_groups.bind_trampolines(g_orig_tb_notify_changed, g_orig_tb_save_default);
        ++active;
        if (!is_hot_reload) {
            log_init("[CSP-Turbo v3.8.4] Command Bar Groups ACTIVE: URToolBarView::PlaceButtons + URToolBarModel::NotifyChanged/SaveDefault.");
        }
    }
    // Feature 16 (v3.8.5, Experimental): Per-Tool Brush Size Lock
    if (g_sym_table.require_engine("Feature 16 (Brush Size Lock)",
            {"PWToolManager::SetParamSLength", "PWToolManager::SetParamSLengthOnVData", "PWBrushSizeChange::MouseDrag"},
            {"PWToolManager::GetMainToolMgr", "PWToolManager::GetActiveVData", "SharedPtr::Dtor"},
            {"PWAppContextPtr"},
            {"URApp.dock_mgr", "PWSash.win_px", "PWSash.win_ctrl"},
            {},
            is_hot_reload ? nullptr : &log_init) &&
        install_sym_hook(g_set_param_slength_hook, base, "PWToolManager::SetParamSLength",
            reinterpret_cast<void*>(&detour_set_param_slength),
            kRvaSetParamSLength, kPrologueSetParamSLength, sizeof(kPrologueSetParamSLength)) &&
        install_sym_hook(g_set_param_slength_vd_hook, base, "PWToolManager::SetParamSLengthOnVData",
            reinterpret_cast<void*>(&detour_set_param_slength_on_vdata),
            kRvaSetParamSLengthOnVData, kPrologueSetParamSLengthOnVData, sizeof(kPrologueSetParamSLengthOnVData)) &&
        install_sym_hook(g_brush_size_drag_hook, base, "PWBrushSizeChange::MouseDrag",
            reinterpret_cast<void*>(&detour_brush_size_change_drag),
            kRvaBrushSizeChangeDrag, kPrologueBrushSizeChangeDrag, sizeof(kPrologueBrushSizeChangeDrag))) {
        g_orig_set_param_slength    = reinterpret_cast<SetParamSLengthFn>(g_set_param_slength_hook.trampoline());
        g_orig_set_param_slength_vd = reinterpret_cast<SetParamSLengthOnVDataFn>(g_set_param_slength_vd_hook.trampoline());
        g_orig_brush_size_drag      = reinterpret_cast<BrushSizeChangeDragFn>(g_brush_size_drag_hook.trampoline());
        // Optional companion hook: reserves a clean right-of-slider padlock slot on expandable Brush Size rows.
        if (install_sym_hook(g_tool_opt_do_layout_hook, base, "PWToolOptionControl::DoLayout",
                reinterpret_cast<void*>(&detour_tool_opt_ctrl_do_layout),
                kRvaToolOptCtrlDoLayout, kPrologueToolOptCtrlDoLayout, sizeof(kPrologueToolOptCtrlDoLayout))) {
            g_orig_tool_opt_do_layout = reinterpret_cast<ToolOptCtrlDoLayoutFn>(g_tool_opt_do_layout_hook.trampoline());
            g_brush_size_lock.bind_do_layout_trampoline(g_orig_tool_opt_do_layout);
        }
        ++active;
        if (!is_hot_reload) {
            log_init("[CSP-Turbo v3.8.5] Brush Size Lock ACTIVE: SetParamSLength + SetParamSLengthOnVData + PWBrushSizeChange::MouseDrag + PWToolOptionControl::DoLayout.");
        }
    }
    // Feature 17 (v3.8.5, Experimental): Side-by-Side Panel Docking (Vertical Divider Splits)
    if (g_sym_table.require_engine("Feature 17 (Vertical Panel Docking)",
            {"PWBooth::OnDropView", "PWBooth::ExecuteDrop", "PWDock::OnChildRemoved", "PWBooth::SetCollapseState"},
            {"PWDock::Create", "PWDock::InsertBefore", "PWDock::Append", "PWBooth::SetFlags"},
            {"DropViewEventSymAnchor"},
            {"PWDock.slots_beg", "PWDock.orient", "PWDock.flags"},
            {"PWDock", "PWBooth"},
            is_hot_reload ? nullptr : &log_init) &&
        install_sym_hook(g_booth_ondrop_hook, base, "PWBooth::OnDropView",
            reinterpret_cast<void*>(&detour_booth_on_drop_view),
            kRvaBoothOnDropView, kPrologueBoothOnDropView, sizeof(kPrologueBoothOnDropView)) &&
        install_sym_hook(g_booth_execdrop_hook, base, "PWBooth::ExecuteDrop",
            reinterpret_cast<void*>(&detour_booth_execute_drop),
            kRvaBoothExecuteDrop, kPrologueBoothExecuteDrop, sizeof(kPrologueBoothExecuteDrop)) &&
        install_sym_hook(g_dock_childrem_hook, base, "PWDock::OnChildRemoved",
            reinterpret_cast<void*>(&detour_dock_on_child_removed),
            kRvaDockOnChildRemoved, kPrologueDockOnChildRemoved, sizeof(kPrologueDockOnChildRemoved))) {
        g_orig_booth_ondrop   = reinterpret_cast<VerticalPanelDockEngine::FnBoothOnDropView>(g_booth_ondrop_hook.trampoline());
        g_orig_booth_execdrop = reinterpret_cast<VerticalPanelDockEngine::FnBoothExecuteDrop>(g_booth_execdrop_hook.trampoline());
        g_orig_dock_childrem  = reinterpret_cast<VerticalPanelDockEngine::FnDockOnChildRemoved>(g_dock_childrem_hook.trampoline());
        if (install_sym_hook(g_booth_set_collapse_hook, base, "PWBooth::SetCollapseState",
                reinterpret_cast<void*>(&detour_booth_set_collapse_state),
                kRvaBoothSetCollapseState, kPrologueBoothSetCollapseState, sizeof(kPrologueBoothSetCollapseState))) {
            g_orig_booth_set_collapse = reinterpret_cast<VerticalPanelDockEngine::FnBoothSetCollapse>(
                g_booth_set_collapse_hook.trampoline());
        }
        ++active;
        if (!is_hot_reload) {
            log_init("[CSP-Turbo v3.8.5] Side-by-Side Panel Docking ACTIVE: PWBooth::OnDropView + ExecuteDrop + PWDock::OnChildRemoved + PWBooth::SetCollapseState.");
        }
    }
    // Engine 49v2: Universal WM_PAINT partial-row slab-zero guard (PWOffscreen::LockTile @ 0x3455C90)
    if (install_sym_hook(g_pwoff_lock_tile_hook, base, "PWOffscreen::LockTile",
            reinterpret_cast<void*>(&detour_pwoff_lock_tile),
            kRvaPWOffLockTile, kProloguePWOffLockTile, sizeof(kProloguePWOffLockTile))) {
        g_orig_pwoff_lock_tile = reinterpret_cast<PWOffLockTileFn>(g_pwoff_lock_tile_hook.trampoline());
        ++active;
        if (!is_hot_reload) {
            log_init("[CSP-Turbo v3.7.47] Engine 49v2 ACTIVE: PWOffscreen::LockTile Partial-Row Slab-Zero Guard.");
        }
    } else {
        log_init("[CSP-Turbo v3.7.47] Engine 49v2 SKIPPED: prologue mismatch.");
    }
    // Engine 77 (v3.7.48): Timeline Track Effective Label Color Memoizer (0x3797520)
    if (install_sym_hook(g_tl_track_eff_color_hook, base, "PWTimeLineTrack::GetEffectiveLabelColor",
            reinterpret_cast<void*>(&detour_tl_track_eff_color),
            kRvaTlTrackEffColor, kPrologueTlTrackEffColor, sizeof(kPrologueTlTrackEffColor))) {
        g_orig_tl_track_eff_color = reinterpret_cast<TlTrackEffColorFn>(g_tl_track_eff_color_hook.trampoline());
        ++active;
        if (!is_hot_reload) {
            log_init("[CSP-Turbo v3.7.48] Engine 77 ACTIVE: Timeline Track Effective Label Color Memoizer (0x3797520).");
        }
    } else {
        log_init("[CSP-Turbo v3.7.48] Engine 77 SKIPPED: prologue mismatch.");
    }
    // Engine 78 (v3.7.49): Zero-Atomic Self-Validating O(1) PWTimeLine::FindTrackByLayer (0x37B5430)
    if (install_sym_hook(g_tl_find_track_hook, base, "PWTimeLine::FindTrackByLayer",
            reinterpret_cast<void*>(&detour_tl_find_track_by_layer),
            kRvaTlFindTrackByLayer, kPrologueTlFindTrackByLayer, sizeof(kPrologueTlFindTrackByLayer))) {
        g_orig_tl_find_track = reinterpret_cast<TlFindTrackByLayerFn>(g_tl_find_track_hook.trampoline());
        ++active;
        if (!is_hot_reload) {
            log_init("[CSP-Turbo v3.7.49] Engine 78 ACTIVE: Zero-Atomic Self-Validating PWTimeLine::FindTrackByLayer (0x37B5430).");
        }
    } else {
        log_init("[CSP-Turbo v3.7.49] Engine 78 SKIPPED: prologue mismatch.");
    }
    // Engine 79 (v3.7.50): Timeline Layer Effective Label Color Memoizer (0x3028CC0)
    if (install_sym_hook(g_tl_layer_eff_color_hook, base, "PWTimeLine::GetLayerEffectiveLabelColor",
            reinterpret_cast<void*>(&detour_tl_layer_eff_color),
            kRvaTlLayerEffColor, kPrologueTlLayerEffColor, sizeof(kPrologueTlLayerEffColor))) {
        g_orig_tl_layer_eff_color = reinterpret_cast<TlLayerEffColorFn>(g_tl_layer_eff_color_hook.trampoline());
        ++active;
        if (!is_hot_reload) {
            log_init("[CSP-Turbo v3.7.50] Engine 79 ACTIVE: Timeline Layer Effective Label Color Memoizer (0x3028CC0).");
        }
    } else {
        log_init("[CSP-Turbo v3.7.50] Engine 79 SKIPPED: prologue mismatch.");
    }
    // Engine 80 (v3.7.51): Timeline Overscan Scroll Cache (PWTrackClipView::Draw @ 0x32B1F10)
    if (install_sym_hook(g_tl_track_clip_draw_hook, base, "PWTrackClipView::Draw",
            reinterpret_cast<void*>(&detour_tl_track_clip_draw),
            kRvaTlTrackClipDraw, kPrologueTlTrackClipDraw, sizeof(kPrologueTlTrackClipDraw))) {
        g_orig_tl_track_clip_draw = reinterpret_cast<TimelineLayoutDrawFn>(g_tl_track_clip_draw_hook.trampoline());
        ++active;
        if (!is_hot_reload) {
            log_init("[CSP-Turbo v3.7.51] Engine 80 ACTIVE: Timeline Overscan Scroll Cache (PWTrackClipView::Draw @ 0x32B1F10).");
        }
    } else {
        log_init("[CSP-Turbo v3.7.51] Engine 80 SKIPPED: prologue mismatch.");
    }
    // Engine 83 PR 2: notify-only Timeline hooks (Gate G-TL Q6 windows: ScrollImpl 15 B, UpdateDirtyFlags 14 B).
    if (g_sym_table.require_engine("Engine 83 (GPU Timeline)",
            {"PWTrackListView::ScrollImpl", "PWTimeLineView::UpdateDirtyFlags", "PWTrackClipView::Draw",
             "PWTimeControllBarView::Draw"},
            {"PWView::GetLocalRect", "PWView::ConvertToWindow", "PWView::GetRootView", "PWView::Invalidate",
             "SharedPtr::Dtor", "TileAcc::Ctor", "TileAcc::Dtor", "TileAcc::LockRect", "TileAcc::Seek",
             "PWOffscreen::IsTileAllocated", "PWOffscreen::GetDefaultAlpha",
             "PWTimeLineModelReader::GetCurrentFrame", "PWTimeLineModelReader::GetFrameIndicatorMode",
             "PWTimeLineModelReader::GetStartFrame", "PWTimeLineModelReader::GetEndFrame"},
            {"PWApplicationColor"},
            {"PWSash.win_px", "PWSash.win_ctrl"},
            {},
            is_hot_reload ? nullptr : &log_init))
    {
        const bool ok_sc = install_sym_hook(g_tl_scroll_impl_hook, base, "PWTrackListView::ScrollImpl",
            reinterpret_cast<void*>(&detour_tl_scroll_impl), kRvaTlScrollImpl, kPrologueTlScrollImpl, sizeof(kPrologueTlScrollImpl));
        const bool ok_df = install_sym_hook(g_tl_update_dirty_hook, base, "PWTimeLineView::UpdateDirtyFlags",
            reinterpret_cast<void*>(&detour_tl_update_dirty_flags), kRvaTlUpdateDirtyFlags, kPrologueTlUpdateDirtyFlags, sizeof(kPrologueTlUpdateDirtyFlags));
        if (ok_sc) g_orig_tl_scroll_impl  = reinterpret_cast<TlScrollImplFn>(g_tl_scroll_impl_hook.trampoline());
        if (ok_df) g_orig_tl_update_dirty = reinterpret_cast<TlUpdateDirtyFlagsFn>(g_tl_update_dirty_hook.trampoline());
        if (ok_sc && ok_df) {
            ++active;
            if (!is_hot_reload) {
                log_init("[CSP-Turbo v1.0.4] Engine 83 ACTIVE (Experimental): GPU Timeline (ScrollImpl 0x323FC30 / UpdateDirtyFlags 0x2E02BE0).");
            }
        } else {
            if (ok_sc) g_tl_scroll_impl_hook.uninstall();
            if (ok_df) g_tl_update_dirty_hook.uninstall();
            g_orig_tl_scroll_impl = nullptr;
            g_orig_tl_update_dirty = nullptr;
            if (!is_hot_reload) log_init("[CSP-Turbo v1.0.4] Engine 83 SKIPPED: prologue mismatch.");
        }
    }
    // Engine 50 (v3.5.9): Zero-Div Fast ViewportBilinear1Px (0x143423AA0)
    if (install_sym_hook(g_viewport_bilinear_1px_hook, base, "ViewportBilinear1Px", reinterpret_cast<void*>(&detour_viewport_bilinear_1px), kRvaViewportBilinear1Px, kPrologueViewportBilinear1Px, sizeof(kPrologueViewportBilinear1Px))) {
        g_orig_viewport_bilinear_1px = reinterpret_cast<ViewportBilinear1PxFn>(g_viewport_bilinear_1px_hook.trampoline());
        ++active;
        if (!is_hot_reload) {
            log_init("[CSP-Turbo v3.5.9] Engine 50 ACTIVE: Zero-Div Fast ViewportBilinear1Px (0x143423AA0).");
        }
    } else {
        log_init("[CSP-Turbo v3.5.9] Engine 50 SKIPPED: prologue mismatch.");
    }
    // Engines 52-54 (v3.5.12): Window/Palette Drag Lag Elimination
    if (install_sym_hook(g_mon_dpi_hook, base, "GetMonitorInfoAndDpi", reinterpret_cast<void*>(&detour_get_mon_info_dpi), kRvaGetMonInfoDpi, kPrologueGetMonInfoDpi, sizeof(kPrologueGetMonInfoDpi))) {
        g_orig_mon_dpi = reinterpret_cast<GetMonInfoDpiFn>(g_mon_dpi_hook.trampoline());
        ++active;
        if (!is_hot_reload) {
            log_init("[CSP-Turbo v3.5.12] Engine 52 ACTIVE: MonitorInfo+DPI 500ms Cache (0x141B61450).");
        }
    } else {
        log_init("[CSP-Turbo v3.5.12] Engine 52 SKIPPED: prologue mismatch.");
    }
    if (install_sym_hook(g_drag_handler_hook, base, "DragHandler",
            reinterpret_cast<void*>(&detour_drag_handler),
            kRvaDragHandler, kPrologueDragHandler, sizeof(kPrologueDragHandler))) {
        g_orig_drag_handler = reinterpret_cast<DragHandlerFn>(g_drag_handler_hook.trampoline());
        ++active;
        if (!is_hot_reload) {
            log_init("[CSP-Turbo v3.5.12] Engine 53 ACTIVE: High-Polling-Rate Window Drag Coalescer (0x141E88D80).");
        }
    } else {
        log_init("[CSP-Turbo v3.5.12] Engine 53 SKIPPED: prologue mismatch.");
    }
    if (install_sym_hook(g_pretranslate_msg_hook, base, "PreTranslateMessage", reinterpret_cast<void*>(&detour_pretranslate_msg), kRvaPreTranslateMsg, kProloguePreTranslateMsg, sizeof(kProloguePreTranslateMsg))) {
        g_orig_pretranslate_msg = reinterpret_cast<PreTranslateMsgFn>(g_pretranslate_msg_hook.trampoline());
        ++active;
        if (!is_hot_reload) {
            log_init("[CSP-Turbo v3.5.16] Turbo Panel Keyboard Focus Guard ACTIVE: PreTranslateMessage (0x141B1F9A0).");
        }
    } else {
        log_init("[CSP-Turbo v3.5.16] Turbo Panel Keyboard Focus Guard SKIPPED: prologue mismatch.");
    }
    // Engine 56v2 (ScopedLock::Ctor striping) removed in v3.7.5 (caused 0xC0000374 heap corruption in 0x1423449F0).
    // Feature 8 (v3.5.28, Experimental): Playback Mouse Scrubbing on Canvas
    if (g_sym_table.require_engine("Feature 8 (Timeline Scrub)",
            {"PWTimeLineController::StartPlayback", "PWTimeLinePlayer::OnTimerTick"},
            {"SteadyClock::NowNs", "PWTimeLine::GetEndFrame", "PWTrack::GetLayer",
             "SharedPtr::Dtor", "PWString::Equals", "PWClip::GetSpeed"},
            {"g_cel_param_name"},
            {"PWTimeLinePlayer.timeline", "PWTimeLinePlayer.use_range",
             "PWTimeLinePlayer.range_start", "PWTimeLinePlayer.range_end",
             "PWLayer.parent_px", "PWLayer.parent_ctrl"},
            {},
            is_hot_reload ? nullptr : &log_init))
    {
        const bool ok_cs = install_sym_hook(g_timeline_ctrl_start_hook, base, "PWTimeLineController::StartPlayback",
            reinterpret_cast<void*>(&detour_timeline_ctrl_start),
            kRvaTimelineCtrlStart, kPrologueTimelineCtrlStart, sizeof(kPrologueTimelineCtrlStart));
        const bool ok_tk = install_sym_hook(g_timeline_player_tick_hook, base, "PWTimeLinePlayer::OnTimerTick",
            reinterpret_cast<void*>(&detour_timeline_player_tick),
            kRvaTimelinePlayerTick, kPrologueTimelinePlayerTick, sizeof(kPrologueTimelinePlayerTick));
        if (ok_cs) g_orig_timeline_ctrl_start  = reinterpret_cast<TimelineCtrlStartFn>(g_timeline_ctrl_start_hook.trampoline());
        if (ok_tk) g_orig_timeline_player_tick = reinterpret_cast<TimelinePlayerTickFn>(g_timeline_player_tick_hook.trampoline());
        g_playback_scrub.bind_orig_emit(g_orig_timeline_emit_frame, &detour_timeline_set_frame, g_orig_timeline_ctrl_start);
        g_playback_scrub.bind_play_mgr_handlers(g_orig_play_mgr_stop, &toggle_native_play_stop_for_scrub);
        if (ok_cs && ok_tk) {
            ++active;
            log_init("[CSP-Turbo v3.7.0] Feature 8 ACTIVE (Experimental): Playback Mouse Scrubbing & Clicks.");
        } else {
            if (ok_cs) g_timeline_ctrl_start_hook.uninstall();
            if (ok_tk) g_timeline_player_tick_hook.uninstall();
            log_init("[CSP-Turbo v3.7.0] Feature 8 SKIPPED: prologue mismatch.");
        }
    }
    // Feature 10 (v3.5.34, Experimental): Temporary Timeline Loop Points (atomic multi-symbol gate)
    if (g_sym_table.require_engine("Feature 10 (Timeline Temp Loop)",
            {"PWTimeControllBarView::Draw", "PWTimeLineLayoutView::Draw", "PWTimeLinePlayer::OnTimerTick"},
            {"PWTimeLine::GetEndFrame", "PWView::GetRootView", "PWView::GetLocalRect",
             "PWView::ConvertToWindow", "PWView::IsTreeVisible", "SharedPtr::Dtor"},
            {"g_loop_play"},
            {"PWTimeLinePlayer.use_range", "PWTimeLinePlayer.range_start", "PWTimeLinePlayer.range_end",
             "PWTimeControllBarView.reader", "PWTimeControllBarView.frame_width", "PWTimeControllBarView.scroll_x",
             "PWSash.win_px", "PWSash.win_ctrl"},
            {},
            is_hot_reload ? nullptr : &log_init))
    {
        const bool ok_rl = install_sym_hook(g_tl_ruler_draw_hook, base, "PWTimeControllBarView::Draw", reinterpret_cast<void*>(&detour_tl_ruler_draw), kRvaTlRulerDraw, kPrologueTlRulerDraw, sizeof(kPrologueTlRulerDraw));
        const bool ok_ly = install_sym_hook(g_tl_layout_draw_hook, base, "PWTimeLineLayoutView::Draw", reinterpret_cast<void*>(&detour_tl_layout_draw), kRvaTlLayoutDraw, kPrologueTlLayoutDraw, sizeof(kPrologueTlLayoutDraw));
        if (ok_rl) g_orig_tl_ruler_draw  = reinterpret_cast<TimelineRulerDrawFn>(g_tl_ruler_draw_hook.trampoline());
        if (ok_ly) g_orig_tl_layout_draw = reinterpret_cast<TimelineLayoutDrawFn>(g_tl_layout_draw_hook.trampoline());
        if (ok_rl && ok_ly) {
            ++active;
            if (!is_hot_reload) {
                log_init("[CSP-Turbo v3.5.34] Feature 10 ACTIVE (Experimental): Temporary Timeline Loop Points (0x142FA4260 / 0x142D553D0).");
            }
        } else if (!is_hot_reload) {
            log_init("[CSP-Turbo v3.5.34] Feature 10 SKIPPED: prologue mismatch.");
        }
    }
    // Experimental (General): Dim eye icon on empty layers (URLayerListView::Draw @ 0xAD6200)
    if (g_sym_table.require_engine("Dim Eye on Empty Layers",
            {"URLayerListView::Draw"},
            {"TileEntry::LockRead", "TileEntry::UnlockRead", "PWLayer::HasProp", "PWLayer::GetPropPtr",
             "PWView::Invalidate", "URApp::GetActiveCanvasModel"},
            {"PWAppContextPtr"},
            {"PWLayer.folder_flags", "PWLayer.children_beg", "PWLayer.children_end"},
            {"URLayerListView"},
            is_hot_reload ? nullptr : &log_init) &&
        install_sym_hook(g_layer_list_draw_hook, base, "URLayerListView::Draw",
                         reinterpret_cast<void*>(&detour_layer_list_draw),
                         kRvaLayerListDraw, kPrologueLayerListDraw, sizeof(kPrologueLayerListDraw))) {
        g_orig_layer_list_draw = reinterpret_cast<LayerListDrawFn>(g_layer_list_draw_hook.trampoline());
        ++active;
        if (!is_hot_reload) {
            log_init("[CSP-Turbo v1.0.3] Dim Eye on Empty Layers ACTIVE (Experimental): URLayerListView::Draw (0xAD6200).");
        }
    } else if (!is_hot_reload) {
        log_init("[CSP-Turbo v1.0.3] Dim Eye on Empty Layers SKIPPED: prologue/symbol mismatch.");
    }
    // Feature 12 (v3.7.0, Experimental): Timeline Folder Ctrl/Alt Click
    if (g_sym_table.require_engine("Feature 12 (Timeline Folder Ctrl/Alt Click)",
            {"PWTimeLineController::SetTrackOpenImpl"},
            {},
            {},
            {},
            {},
            is_hot_reload ? nullptr : &log_init))
    {
        const bool ok_tf = install_sym_hook(
            g_tl_set_track_open_hook, base, "PWTimeLineController::SetTrackOpenImpl",
            reinterpret_cast<void*>(&detour_tl_set_track_open_impl),
            kRvaTlSetTrackOpenImpl, kPrologueTlSetTrackOpenImpl, sizeof(kPrologueTlSetTrackOpenImpl));
        if (ok_tf) {
            g_orig_tl_set_track_open = reinterpret_cast<TimelineSetTrackOpenImplFn>(g_tl_set_track_open_hook.trampoline());
            ++active;
            if (!is_hot_reload) {
                log_init("[CSP-Turbo v3.7.0] Feature 12 ACTIVE (Experimental): Timeline Folder Ctrl/Alt Click.");
            }
        } else if (!is_hot_reload) {
            log_init("[CSP-Turbo v3.7.0] Feature 12 SKIPPED: prologue mismatch.");
        }
    }
    // Feature 9 (v3.5.30, Experimental): Redo Recovery / Bidirectional Undo Tree
    if (g_sym_table.require_engine("Feature 9 (Redo Recovery)",
            {"PWDoCommandStack::EraseRange", "PWCanvasModel::~PWCanvasModel", "PWDoCommandStack::~PWDoCommandStack"},
            {"PWUndoModel::GetStack", "PWUndoModel::UndoCount", "PWUndoModel::RedoCount", "PWDoCommandStack::ListInsertBefore"},
            {},
            {},
            {"PWCanvasModel"},
            is_hot_reload ? nullptr : &log_init))
    {
        const bool ok_er = install_sym_hook(g_stack_erase_range_hook, base, "PWDoCommandStack::EraseRange",
            reinterpret_cast<void*>(&detour_stack_erase_range),
            kRvaStackEraseRange, kPrologueStackEraseRange, sizeof(kPrologueStackEraseRange));
        const bool ok_cd = install_sym_hook(g_canvas_model_dtor_hook, base, "PWCanvasModel::~PWCanvasModel",
            reinterpret_cast<void*>(&detour_canvas_model_dtor),
            kRvaCanvasModelDtor, kPrologueCanvasModelDtor, sizeof(kPrologueCanvasModelDtor));
        const bool ok_sd = install_sym_hook(g_stack_dtor_hook, base, "PWDoCommandStack::~PWDoCommandStack",
            reinterpret_cast<void*>(&detour_stack_dtor),
            kRvaStackDtor, kPrologueStackDtor, sizeof(kPrologueStackDtor));
        if (ok_er) g_orig_stack_erase_range = reinterpret_cast<StackEraseRangeFn>(g_stack_erase_range_hook.trampoline());
        if (ok_cd) g_orig_canvas_model_dtor = reinterpret_cast<CanvasModelDtorFn>(g_canvas_model_dtor_hook.trampoline());
        if (ok_sd) g_orig_stack_dtor        = reinterpret_cast<StackDtorFn>(g_stack_dtor_hook.trampoline());
        g_redo_recovery.bind_trampolines(g_orig_stack_erase_range, reinterpret_cast<UndoNotifyBatchRawFn>(g_orig_undo_notifyb));
        if (ok_er && ok_cd && ok_sd) {
            ++active;
            log_init("[CSP-Turbo v3.7.0] Feature 9 ACTIVE (Experimental): Redo Recovery Undo Tree.");
        } else {
            if (ok_er) g_stack_erase_range_hook.uninstall();
            if (ok_cd) g_canvas_model_dtor_hook.uninstall();
            if (ok_sd) g_stack_dtor_hook.uninstall();
            log_init("[CSP-Turbo v3.7.0] Feature 9 SKIPPED: prologue mismatch.");
        }
    }
    {
        void* orig_mw = nullptr;
        if (g_hot_pool && g_hot_pool->register_or_swap_iat(
                hMain, "USER32.dll", "MoveWindow",
                reinterpret_cast<void*>(&iat_MoveWindow), g_my_generation, &orig_mw)) {
            g_orig_MoveWindow = reinterpret_cast<MoveWindowFn>(orig_mw);
            ++active;
            if (!is_hot_reload) {
                log_init("[CSP-Turbo v3.5.14] Engine 54 ACTIVE: Fast Pure-Translation MoveWindow Indirect IAT Guard.");
            }
        } else {
            log_init("[CSP-Turbo v3.5.14] Engine 54 SKIPPED: USER32!MoveWindow IAT failed.");
        }
        void* orig_edm = nullptr;
        if (g_hot_pool && g_hot_pool->register_or_swap_iat(
                hMain, "USER32.dll", "EnumDisplayMonitors",
                reinterpret_cast<void*>(&iat_EnumDisplayMonitors), g_my_generation, &orig_edm)) {
            g_orig_EnumDisplayMonitors = reinterpret_cast<EnumDisplayMonitorsFn>(orig_edm);
            ++active;
            if (!is_hot_reload) {
                log_init("[CSP-Turbo v3.5.14] Engine 55 ACTIVE: EnumDisplayMonitors 500ms Indirect IAT Cache.");
            }
        } else {
            log_init("[CSP-Turbo v3.5.14] Engine 55 SKIPPED: USER32!EnumDisplayMonitors IAT failed.");
        }
        // Engine 57v2 (v3.5.25): Zero-Syscall USER32!GetPropW + GetCapture IAT Cache (15/16 IAT slots!)
        void *o_gp = nullptr, *o_sp = nullptr, *o_rp = nullptr, *o_gc = nullptr, *o_sc = nullptr, *o_rc = nullptr, *o_dw = nullptr;
        if (g_hot_pool &&
            g_hot_pool->register_or_swap_iat(hMain, "USER32.dll", "SetPropW",       reinterpret_cast<void*>(&iat_SetPropW),       g_my_generation, &o_sp) &&
            g_hot_pool->register_or_swap_iat(hMain, "USER32.dll", "RemovePropW",    reinterpret_cast<void*>(&iat_RemovePropW),    g_my_generation, &o_rp) &&
            g_hot_pool->register_or_swap_iat(hMain, "USER32.dll", "SetCapture",     reinterpret_cast<void*>(&iat_SetCapture),     g_my_generation, &o_sc) &&
            g_hot_pool->register_or_swap_iat(hMain, "USER32.dll", "ReleaseCapture", reinterpret_cast<void*>(&iat_ReleaseCapture), g_my_generation, &o_rc) &&
            g_hot_pool->register_or_swap_iat(hMain, "USER32.dll", "DestroyWindow",  reinterpret_cast<void*>(&iat_DestroyWindow),  g_my_generation, &o_dw) &&
            g_hot_pool->register_or_swap_iat(hMain, "USER32.dll", "GetPropW",       reinterpret_cast<void*>(&iat_GetPropW),       g_my_generation, &o_gp) &&
            g_hot_pool->register_or_swap_iat(hMain, "USER32.dll", "GetCapture",     reinterpret_cast<void*>(&iat_GetCapture),     g_my_generation, &o_gc)) {
            g_orig_SetPropW       = reinterpret_cast<SetPropWFn>(o_sp);
            g_orig_RemovePropW    = reinterpret_cast<RemovePropWFn>(o_rp);
            g_orig_SetCapture     = reinterpret_cast<SetCaptureFn>(o_sc);
            g_orig_ReleaseCapture = reinterpret_cast<ReleaseCaptureFn>(o_rc);
            g_orig_DestroyWindow  = reinterpret_cast<DestroyWindowFn>(o_dw);
            g_orig_GetPropW       = reinterpret_cast<GetPropWFn>(o_gp);
            g_orig_GetCapture     = reinterpret_cast<GetCaptureFn>(o_gc);
            ++active;
            if (!is_hot_reload) {
                log_init("[CSP-Turbo v3.5.25] Engine 57v2 ACTIVE: Zero-Syscall USER32!GetPropW + GetCapture IAT Cache.");
            }
        } else if (!is_hot_reload) {
            log_init("[CSP-Turbo v3.5.25] Engine 57v2 SKIPPED: USER32!GetPropW/GetCapture IAT failed.");
        }

        // Feature 3 (v3.7.3): Smart Fill v6 (CSP 5.2.1.0 @ 0x278D080 + 20 verified helpers)
        if (g_sym_table.require_engine("Feature 3 (Smart Fill)",
                {"PWFloodFill::Execute"},
                {"PWFloodFill::RenderRefRect", "PWOffscreen::GetTileIdx", "PWOffscreen::GetTileRect",
                 "PWOffscreen::Create", "PWOffscreen::Resize", "PWOffscreen::ClipSelection",
                 "TileAcc::Ctor", "TileAcc::Dtor", "TileAcc::LockRect", "TileAcc::Seek",
                 "TileAcc::GetRgbPtr", "TileAcc::GetAlphaPtr", "TileAcc::GetRgbStride",
                 "TileAcc::GetAlphaStride", "TileAcc::GetRgbBpp", "TileAcc::GetAlphaBpp",
                 "TileIter::CtorAll", "TileIter::Next", "PWOffscreen::GetW", "PWOffscreen::GetH"},
                {}, {}, {}, is_hot_reload ? nullptr : &log_init) &&
            install_sym_hook(g_flood_fill_hook, base, "PWFloodFill::Execute",
                             reinterpret_cast<void*>(&detour_flood_fill_execute),
                             kRvaFloodFillExecute, kPrologueFloodFillExecute, sizeof(kPrologueFloodFillExecute))) {
            g_orig_flood_fill = reinterpret_cast<FloodFillExecuteFn>(g_flood_fill_hook.trampoline());
            ++active;
            log_init("[CSP-Turbo v3.7.3] Feature 3 ACTIVE: Smart Fill v6 (0x278D080).");
            if (g_sym_table.require_engine("Feature 14 (Smart Fill Retro-Active Unfill)",
                    {"PWFillTool::CommitFill"},
                    {"PWUndoModel::GetStack", "PWUndoModel::UndoCount", "PWUndoCmd::Create"},
                    {}, {}, {}, is_hot_reload ? nullptr : &log_init) &&
                install_sym_hook(g_fill_commit_hook, base, "PWFillTool::CommitFill",
                                 reinterpret_cast<void*>(&detour_fill_commit),
                                 kRvaFillToolCommit, kPrologueFillToolCommit, sizeof(kPrologueFillToolCommit))) {
                g_orig_fill_commit = reinterpret_cast<FillCommitFn>(g_fill_commit_hook.trampoline());
                wire_smart_fill_host_callbacks();
                ++active;
                log_init("[CSP-Turbo v3.7.65] Feature 14 ACTIVE (Experimental): Smart Fill Retro-Active Unfill + Leak Dam / Let Through (0x319A820).");
            } else {
                log_init("[CSP-Turbo v3.7.65] Feature 14 SKIPPED: PWFillTool::CommitFill prologue/symbol mismatch.");
            }
        } else {
            log_init("[CSP-Turbo v3.7.3] Feature 3 SKIPPED: prologue/symbol mismatch.");
        }

        // Feature 14b (v1.0.2 / Issue #101): Independent PWModifierKeyTable overrides for both
        // Smart Fill (Quick Unfill + active session Ctrl/Shift) and Shift-Line Angle Snap (Brush family).
        g_sym_table.resolve_runtime_rtti_vtables({
            { "PWBrushTool",         ".?AVPWBrushTool@Planeswalker@@" },
            { "PWCopyStampTool",     ".?AVPWCopyStampTool@Planeswalker@@" },
            { "PWBrushTrackingTool", ".?AVPWBrushTrackingTool@Planeswalker@@" },
            { "PWFillTool",          ".?AVPWFillTool@Planeswalker@@" },
        });
        if (g_sym_table.require_engine("Feature 14b (Tool Modifier Overrides)",
                {"PWModifierKeyTable::LookupActions", "PWModifierKeyTable::LookupShiftAction",
                 "PWModifierKeyTable::ResolveToolShift"},
                {"PWToolManager::GetMainToolMgr", "SharedPtr::Dtor"},
                {}, {}, {}, is_hot_reload ? nullptr : &log_init)) {
            const bool ok_ma = install_sym_hook(g_mod_lookup_actions_hook, base, "PWModifierKeyTable::LookupActions",
                                                reinterpret_cast<void*>(&detour_modifier_lookup_actions),
                                                kRvaModifierLookupActions, kPrologueModifierLookupActions,
                                                sizeof(kPrologueModifierLookupActions));
            const bool ok_ms = install_sym_hook(g_mod_lookup_shift_action_hook, base, "PWModifierKeyTable::LookupShiftAction",
                                                reinterpret_cast<void*>(&detour_modifier_lookup_shift_action),
                                                kRvaModifierLookupShiftAction, kPrologueModifierLookupShiftAction,
                                                sizeof(kPrologueModifierLookupShiftAction));
            const bool ok_mr = install_sym_hook(g_mod_resolve_tool_shift_hook, base, "PWModifierKeyTable::ResolveToolShift",
                                                reinterpret_cast<void*>(&detour_modifier_resolve_tool_shift),
                                                kRvaModifierResolveToolShift, kPrologueModifierResolveToolShift,
                                                sizeof(kPrologueModifierResolveToolShift));
            if (ok_ma) {
                g_orig_modifier_lookup_actions = reinterpret_cast<ModifierLookupActionsFn>(g_mod_lookup_actions_hook.trampoline());
                ++active;
            }
            if (ok_ms) {
                g_orig_modifier_lookup_shift_action = reinterpret_cast<ModifierLookupShiftActionFn>(g_mod_lookup_shift_action_hook.trampoline());
                ++active;
            }
            if (ok_mr) {
                g_orig_modifier_resolve_tool_shift = reinterpret_cast<ModifierResolveToolShiftFn>(g_mod_resolve_tool_shift_hook.trampoline());
                ++active;
            }
            if (ok_ma && ok_ms && ok_mr) {
                log_init("[CSP-Turbo v1.0.2] Feature 14b ACTIVE (Experimental): Tool modifier overrides via PWToolVariant -> PWToolManager RB-tree (0x2C0A470/610/B70).");
                log_init(g_sym_table.vtable_rva("PWBrushTool") != 0ULL
                    ? "[CSP-Turbo v1.0.4] Shift-Line Angle Snap ACTIVE (Experimental): Shift+<snap key> on Brush tools resolves as Shift."
                    : "[CSP-Turbo v1.0.4] Shift-Line Angle Snap SKIPPED: PWBrushTool vtable missing.");
            }
        }

        // Engine 63a (v3.7.3, Experimental): AVX2 PWBrushToolStroke::MergeAlpha15to8 (0x326A670)
        if (g_sym_table.require_engine("Engine 63a (Brush MergeAlpha15to8 AVX2)",
                {"PWBrushToolStroke::MergeAlpha15to8"},
                {"PWBrushDraw::GetStrokeOffscreen", "TileAcc::Ctor", "TileAcc::Dtor", "TileAcc::LockRect",
                 "TileAcc::Seek", "TileAcc::GetAlphaPtr", "TileAcc::GetAlphaStride",
                 "TileIter::CtorAll", "TileIter::Next", "SharedPtr::Dtor"},
                {}, {}, {}, is_hot_reload ? nullptr : &log_init) &&
            install_sym_hook(g_brush_merge_hook, base, "PWBrushToolStroke::MergeAlpha15to8",
                             reinterpret_cast<void*>(&detour_brush_merge_alpha15to8),
                             kRvaBrushMergeAlpha15to8, kPrologueBrushMergeAlpha15to8, sizeof(kPrologueBrushMergeAlpha15to8))) {
            g_orig_brush_merge = reinterpret_cast<BrushMergeAlpha15to8Fn>(g_brush_merge_hook.trampoline());
            ++active;
            log_init("[CSP-Turbo v3.7.3] Engine 63a ACTIVE (Experimental): AVX2 Brush MergeAlpha15to8 (0x326A670).");
        } else {
            log_init("[CSP-Turbo v3.7.3] Engine 63a SKIPPED: prologue/symbol mismatch.");
        }

        // Engine 63b (v3.7.3, Experimental): Windows Ink Pointer Device Cache (USER32 IAT slots 15 & 16 / 16)
        {
            void* orig_pdr = nullptr;
            void* orig_pdp = nullptr;
            const bool ok_pdr = g_hot_pool && g_hot_pool->register_or_swap_iat(
                hMain, "USER32.dll", "GetPointerDeviceRects",
                reinterpret_cast<void*>(&iat_GetPointerDeviceRects), g_my_generation, &orig_pdr);
            const bool ok_pdp = g_hot_pool && g_hot_pool->register_or_swap_iat(
                hMain, "USER32.dll", "GetPointerDeviceProperties",
                reinterpret_cast<void*>(&iat_GetPointerDeviceProperties), g_my_generation, &orig_pdp);
            if (ok_pdr && ok_pdp) {
                g_orig_GetPointerDeviceRects = reinterpret_cast<WindowsInkDeviceCache::GetPtrRectsFn>(orig_pdr);
                g_orig_GetPointerDeviceProps = reinterpret_cast<WindowsInkDeviceCache::GetPtrPropsFn>(orig_pdp);
                ++active;
                log_init("[CSP-Turbo v3.7.3] Engine 63b ACTIVE (Experimental): Windows Ink Pointer Device IAT Cache (slots 15-16/16).");
            } else {
                log_init("[CSP-Turbo v3.7.3] Engine 63b SKIPPED: USER32!GetPointerDevice* IAT failed.");
            }
        }

        // Engine 64 (v3.7.3, Experimental): AVX2 + Exact 64-bit Recip PWOffscreenMipmap::Downsample_8bit (0x3471460)
        if (g_sym_table.require_engine("Engine 64 (Mipmap Downsample_8bit AVX2)",
                {"PWOffscreenMipmap::Downsample_8bit"},
                {"TileAcc::GetAlphaPtr", "TileAcc::GetRgbPtr", "TileAcc::GetAlphaStride",
                 "TileAcc::GetRgbStride", "TileAcc::GetAlphaBpp", "TileAcc::GetRgbBpp"},
                {}, {}, {}, is_hot_reload ? nullptr : &log_init) &&
            install_sym_hook(g_mipmap_ds_hook, base, "PWOffscreenMipmap::Downsample_8bit",
                             reinterpret_cast<void*>(&detour_mipmap_downsample_8bit),
                             kRvaMipmapDownsample8bit, kPrologueMipmapDownsample8bit, sizeof(kPrologueMipmapDownsample8bit))) {
            g_orig_mipmap_ds = reinterpret_cast<MipmapDownsample8bitFn>(g_mipmap_ds_hook.trampoline());
            ++active;
            log_init("[CSP-Turbo v3.7.3] Engine 64 ACTIVE (Experimental): AVX2 Mipmap Downsample_8bit (0x3471460).");
        } else {
            log_init("[CSP-Turbo v3.7.3] Engine 64 SKIPPED: prologue/symbol mismatch.");
        }

        // Engine 65 (v3.7.3, Experimental): Timeline Dirty-Strip Playhead Invalidation (0x323D630)
        if (g_sym_table.require_engine("Engine 65 (Timeline Dirty-Strip Playhead)",
                {"TimelinePanel::InvalidatePlayhead"},
                {"PWView::GetRootView", "PWView::GetLocalRect", "PWView::ConvertToWindow", "SharedPtr::Dtor"},
                {},
                {"PWTimeControllBarView.frame_width", "PWTimeControllBarView.scroll_x"},
                {"PWTimeControllBarView"},
                is_hot_reload ? nullptr : &log_init) &&
            install_sym_hook(g_tl_inv_playhead_hook, base, "TimelinePanel::InvalidatePlayhead",
                             reinterpret_cast<void*>(&detour_tl_playhead_invalidate),
                             kRvaTlInvalidatePlayhead, kPrologueTlInvalidatePlayhead, sizeof(kPrologueTlInvalidatePlayhead))) {
            g_orig_tl_inv_playhead = reinterpret_cast<TlInvalidatePlayheadFn>(g_tl_inv_playhead_hook.trampoline());
            ++active;
            log_init("[CSP-Turbo v3.7.3] Engine 65 ACTIVE (Experimental): Timeline Dirty-Strip Playhead Invalidation (0x323D630).");
        } else {
            log_init("[CSP-Turbo v3.7.3] Engine 65 SKIPPED: prologue/symbol mismatch.");
        }

        // Engine 66 (v3.7.3, Experimental): Thread-Local Exact CIccParametricCurve::Apply LUT Cache (0x3B373B0)
        if (install_sym_hook(g_icc_trc_hook, base, "CIccParametricCurve::Apply",
                             reinterpret_cast<void*>(&detour_icc_trc_apply),
                             kRvaIccParametricApply, kPrologueIccParametricApply, sizeof(kPrologueIccParametricApply))) {
            g_orig_icc_trc = reinterpret_cast<IccTrcCacheTurbo::CurveApplyFn>(g_icc_trc_hook.trampoline());
            ++active;
            log_init("[CSP-Turbo v3.7.3] Engine 66 ACTIVE (Experimental): Exact IccDEV Parametric TRC LUT Cache (0x3B373B0).");
        } else {
            log_init("[CSP-Turbo v3.7.3] Engine 66 SKIPPED: prologue mismatch.");
        }

        // Engine 67 (v3.7.7, Experimental): Timeline Cel Label Sprite Cache (0x3021710)
        if (install_sym_hook(g_tl_cel_label_hook, base, "DrawTimelineCelLabel",
                             reinterpret_cast<void*>(&detour_draw_tl_cel_label),
                             kRvaDrawTimelineCelLabel, kPrologueDrawTimelineCelLabel, sizeof(kPrologueDrawTimelineCelLabel))) {
            g_orig_draw_tl_cel_label = reinterpret_cast<DrawTimelineCelLabelFn>(g_tl_cel_label_hook.trampoline());
            ++active;
            log_init("[CSP-Turbo v3.7.7] Engine 67 ACTIVE (Experimental): Timeline Cel Label Sprite Cache (0x3021710).");
        } else {
            log_init("[CSP-Turbo v3.7.7] Engine 67 SKIPPED: prologue mismatch.");
        }

        // Engine 68 (v3.7.7/v3.7.34, Experimental): Full-Scanline In-Tile AVX2 Viewport Bilinear Resampler (0x34C4A80)
        if (install_sym_hook(g_vp_bilinear_scanline_hook, base, "ViewportBilinearResample",
                             reinterpret_cast<void*>(&detour_vp_bilinear_scanline),
                             kRvaViewportBilinearResample, kPrologueViewportBilinearResample, sizeof(kPrologueViewportBilinearResample))) {
            g_orig_vp_bilinear_scanline = reinterpret_cast<ViewportBilinearResampleFn>(g_vp_bilinear_scanline_hook.trampoline());
            ++active;
            log_init("[CSP-Turbo v3.7.34] Engine 68 ACTIVE (Experimental): Full-Scanline AVX2 Viewport Bilinear Resampler (0x34C4A80, all filter sizes).");
        } else {
            log_init("[CSP-Turbo v3.7.34] Engine 68 SKIPPED: prologue mismatch.");
        }

        // Engine 70 (v3.7.34, Experimental): Full-Scanline In-Tile AVX2 Viewport Area-Box Resampler (0x34CBFD0)
        if (install_sym_hook(g_vp_areabox_scanline_hook, base, "ViewportAreaBoxResample",
                             reinterpret_cast<void*>(&detour_vp_areabox_scanline),
                             kRvaViewportAreaBoxResample, kPrologueViewportAreaBoxResample, sizeof(kPrologueViewportAreaBoxResample))) {
            g_orig_vp_areabox_scanline = reinterpret_cast<ViewportBilinearResampleFn>(g_vp_areabox_scanline_hook.trampoline());
            ++active;
            log_init("[CSP-Turbo v3.7.34] Engine 70 ACTIVE (Experimental): Full-Scanline AVX2 Viewport Area-Box Resampler (0x34CBFD0).");
        } else {
            log_init("[CSP-Turbo v3.7.34] Engine 70 SKIPPED: prologue mismatch.");
        }
        // Engine 70b (v3.8.5, Experimental): Full-Scanline Separable AVX2 Viewport Area-Box Downscaler (0x34C6590)
        if (install_sym_hook(g_vp_areabox_downscale_hook, base, "ViewportAreaBoxDownscale",
                             reinterpret_cast<void*>(&detour_vp_areabox_downscale),
                             kRvaViewportAreaBoxDownscale, kPrologueViewportAreaBoxDownscale, sizeof(kPrologueViewportAreaBoxDownscale))) {
            g_orig_vp_areabox_downscale = reinterpret_cast<ViewportBilinearResampleFn>(g_vp_areabox_downscale_hook.trampoline());
            ++active;
            log_init("[CSP-Turbo v3.8.5] Engine 70b ACTIVE (Experimental): Full-Scanline Separable AVX2 Viewport Area-Box Downscaler (0x34C6590).");
        } else {
            log_init("[CSP-Turbo v3.8.5] Engine 70b SKIPPED: prologue mismatch.");
        }
        log_init("[CSP-Turbo v3.7.34] Engine 69 ACTIVE (Experimental): 120+ FPS Viewport Paint Pacer (WM_PAINT starvation guard).");
        log_init("[CSP-Turbo v3.7.41] Engine 72 ACTIVE (Experimental): DirectComposition + D3D11 Hardware Flip-Model Presenter.");
        if (install_sym_hook(g_canvas_view_paint_hook, base, "CanvasViewRenderer::Paint",
                             reinterpret_cast<void*>(&detour_canvas_view_paint),
                             kRvaCanvasViewPaint, kPrologueCanvasViewPaint, sizeof(kPrologueCanvasViewPaint))) {
            g_orig_canvas_view_paint = reinterpret_cast<CanvasViewPaintFn>(g_canvas_view_paint_hook.trampoline());
            ++active;
            log_init("[CSP-Turbo v3.7.52] Engine 72v2 ACTIVE (Experimental): D3D11 Hardware GPU Direct Viewport Transform (0x2508AE0) + Engine 75v4 Timeline BBox Guard.");
        } else {
            log_init("[CSP-Turbo v3.7.52] Engine 72v2 SKIPPED: prologue mismatch.");
        }
        if (install_sym_hook(g_canvas_ruler_rebuild_hook, base, "CanvasRulerView::RebuildCache",
                             reinterpret_cast<void*>(&detour_canvas_ruler_rebuild),
                             kRvaCanvasRulerRebuild, kPrologueCanvasRulerRebuild, sizeof(kPrologueCanvasRulerRebuild))) {
            g_orig_canvas_ruler_rebuild = reinterpret_cast<CanvasRulerRebuildFn>(g_canvas_ruler_rebuild_hook.trampoline());
            ++active;
            log_init("[CSP-Turbo v3.7.53] Engine 72v2b ACTIVE (Experimental): 60Hz CanvasRulerView Cache Pacer during GPU Direct Viewport (0x2FEF6C0).");
        } else {
            log_init("[CSP-Turbo v3.7.53] Engine 72v2b SKIPPED: prologue mismatch.");
        }

        // Engine 73 (v3.7.43, Experimental): PWCanvasGuideObjectView Structural Guide-Layer Filter Cache
        {
            const bool ok_li = install_sym_hook(g_layer_iter_next_hook, base, "PWLayerIter::Next",
                reinterpret_cast<void*>(&detour_layer_iter_next),
                kRvaLayerIterNext, kPrologueLayerIterNext, sizeof(kPrologueLayerIterNext));
            const bool ok_ru = install_sym_hook(g_guide_ruler_draw_hook, base, "PWRulerGuideObject::Draw",
                reinterpret_cast<void*>(&detour_guide_ruler_draw),
                kRvaGuideRulerDraw, kPrologueGuideRulerDraw, sizeof(kPrologueGuideRulerDraw));
            const bool ok_fl = install_sym_hook(g_guide_frame_line_draw_hook, base, "PWFrameLineGuideObject::Draw",
                reinterpret_cast<void*>(&detour_guide_frame_line_draw),
                kRvaGuideFrameLineDraw, kPrologueGuideFrameLineDraw, sizeof(kPrologueGuideFrameLineDraw));
            const bool ok_2d = install_sym_hook(g_guide_2d_cam_draw_hook, base, "PW2DCameraGuideObject::Draw",
                reinterpret_cast<void*>(&detour_guide_2d_cam_draw),
                kRvaGuide2DCamDraw, kPrologueGuide2DCamDraw, sizeof(kPrologueGuide2DCamDraw));
            const bool ok_af = install_sym_hook(g_guide_anim_frame_draw_hook, base, "PWAnimationAllLayerFrameGuideObject::Draw",
                reinterpret_cast<void*>(&detour_guide_anim_frame_draw),
                kRvaGuideAnimFrameDraw, kPrologueGuideAnimFrameDraw, sizeof(kPrologueGuideAnimFrameDraw));
            const bool ok_al = install_sym_hook(g_guide_anim_locus_draw_hook, base, "PWAnimationLocusGuideObject::Draw",
                reinterpret_cast<void*>(&detour_guide_anim_locus_draw),
                kRvaGuideAnimLocusDraw, kPrologueGuideAnimLocusDraw, sizeof(kPrologueGuideAnimLocusDraw));
            const bool ok_gv = install_sym_hook(g_guide_view_draw_hook, base, "PWCanvasGuideObjectView::Draw",
                reinterpret_cast<void*>(&detour_guide_view_draw),
                kRvaGuideViewDraw, kPrologueGuideViewDraw, sizeof(kPrologueGuideViewDraw));
            if (ok_li) g_orig_layer_iter_next       = reinterpret_cast<PWLayerIterNextFn>(g_layer_iter_next_hook.trampoline());
            if (ok_ru) g_orig_guide_ruler_draw      = reinterpret_cast<PWGuideDrawFn>(g_guide_ruler_draw_hook.trampoline());
            if (ok_fl) g_orig_guide_frame_line_draw = reinterpret_cast<PWGuideDrawFn>(g_guide_frame_line_draw_hook.trampoline());
            if (ok_2d) g_orig_guide_2d_cam_draw     = reinterpret_cast<PWGuideDrawFn>(g_guide_2d_cam_draw_hook.trampoline());
            if (ok_af) g_orig_guide_anim_frame_draw = reinterpret_cast<PWGuideDrawFn>(g_guide_anim_frame_draw_hook.trampoline());
            if (ok_al) g_orig_guide_anim_locus_draw = reinterpret_cast<PWGuideDrawFn>(g_guide_anim_locus_draw_hook.trampoline());
            if (ok_gv) g_orig_guide_view_draw       = reinterpret_cast<PWGuideViewDrawFn>(g_guide_view_draw_hook.trampoline());
            if (ok_li && ok_ru && ok_fl && ok_2d && ok_af && ok_al) {
                active += ok_gv ? 7 : 6;
                log_init("[CSP-Turbo v3.7.44] Engine 73 ACTIVE (Experimental): PWCanvasGuideObjectView Structural Guide-Layer Filter Cache (5 guides).");
            } else {
                log_init("[CSP-Turbo v3.7.44] Engine 73 PARTIAL/SKIPPED: prologue mismatch.");
            }
        }
        // Engine 74 (v3.7.45, Experimental): High-Frequency Stylus Input Uncapper (PWInputStabilizer::PushPoint @ 0x1B7EB20)
        if (install_sym_hook(g_input_stab_push_hook, base, "PWInputStabilizer::PushPoint",
                             reinterpret_cast<void*>(&detour_input_stabilizer_push),
                             kRvaInputStabilizerPush, kPrologueInputStabilizerPush, sizeof(kPrologueInputStabilizerPush))) {
            g_orig_input_stab_push = reinterpret_cast<PWInputStabilizerPushFn>(g_input_stab_push_hook.trampoline());
            ++active;
            log_init("[CSP-Turbo v3.7.45] Engine 74 ACTIVE (Experimental): High-Frequency Stylus Input Uncapper (0x1B7EB20, removes 10ms/64Hz pkTime lock) + Engine 75 Ruler-Tick Guard + Engine 69v3 VBlank Phase-Lock.");
        } else {
            log_init("[CSP-Turbo v3.7.45] Engine 74 SKIPPED: prologue mismatch.");
        }
        // Engine 76 (v3.7.46, Experimental / Brush & Input Turbo): O(log M) LayerPropSet::Contains + O(1) empty CollectTree
        if (install_sym_hook(g_layer_propset_contains_hook, base, "LayerPropSet::Contains",
                             reinterpret_cast<void*>(&detour_layer_propset_contains),
                             kRvaLayerPropSetContains, kPrologueLayerPropSetContains, sizeof(kPrologueLayerPropSetContains)) &&
            install_sym_hook(g_layer_propset_collect_hook, base, "LayerPropSet::CollectTree",
                             reinterpret_cast<void*>(&detour_layer_propset_collect),
                             kRvaLayerPropSetCollect, kPrologueLayerPropSetCollect, sizeof(kPrologueLayerPropSetCollect))) {
            g_orig_layer_propset_contains = reinterpret_cast<LayerPropSetContainsFn>(g_layer_propset_contains_hook.trampoline());
            g_orig_layer_propset_collect  = reinterpret_cast<LayerPropSetCollectFn>(g_layer_propset_collect_hook.trampoline());
            active += 2;
            log_init("[CSP-Turbo v3.7.46] Engine 76 ACTIVE (Experimental): O(log M) LayerPropSet::Contains (0x25A6F50) + O(1) empty CollectTree (0x25AA1E0).");
        } else {
            log_init("[CSP-Turbo v3.7.46] Engine 76 SKIPPED: prologue mismatch.");
        }
        flush_wave_b_stats_log(true);
    }

    // Atomically lock packed trampoline pages RX & patch targets BEFORE switching detours live!
    tramp_batch_guard.commit();
    // Atomically activate ALL hooks for this generation (and bypass any removed slots from older gens!)
    if (g_hot_pool) {
        g_hot_pool->commit_generation(g_my_generation);
    }
    if (!is_hot_reload) {
        wchar_t abi_sig[256]{};
        std::swprintf(
            abi_sig, 256,
            L"ctx=%zu|cfg=%zu|st=%zu|pl=%zu|pf=%zu|sl=%zu|iv=%zu|fp=%zu|ph=%zu|fh=%zu|at=%zu",
            sizeof(HotReloadHostContext), sizeof(TurboConfig), sizeof(TurboStats),
            sizeof(TurboWorkerPool), sizeof(ParallelForPool), sizeof(VirtualTileSlabPool),
            sizeof(InvalidateRectCoalescer), sizeof(TurboFeaturesPanel), sizeof(CspNativePaletteHost),
            sizeof(RunningFileHistoryEngine), sizeof(AutoToolSwitcher)
        );
        SetEnvironmentVariableW(L"_CSPTURBO_GEN0_ABI_SIZES", abi_sig);
    }
    return active;
}

static int hot_attach_impl(HotReloadHostContext* ctx) {
    if (!ctx || ctx->abi_version != kHotReloadAbiVersion || !ctx->hook_pool || !ctx->exe_base ||
        !ctx->shared_cfg || !ctx->shared_stats || !ctx->shared_live_enabled ||
        !ctx->shared_pool || !ctx->shared_pfor_pool || !ctx->shared_slab_pool ||
        !ctx->shared_inv_coalescer || !ctx->shared_features_panel ||
        !ctx->shared_file_history || !ctx->shared_auto_tool) {
        return -1;
    }
    if (ctx->cfg_cap_bytes < kTurboConfigExtOffset + sizeof(TurboConfigExt) || ctx->stats_cap_bytes < sizeof(TurboStats)) {
        return -2;
    }

    // Systemic Hot-Reload ABI Safety Gate: verify EVERY shared Gen-0 class size matches byte-for-byte
    // BEFORE dereferencing ANY ctx->shared_* pointer (refuses mismatch cleanly instead of crashing CSP!).
    {
        wchar_t cur_sig[256]{};
        std::swprintf(
            cur_sig, 256,
            L"ctx=%zu|cfg=%zu|st=%zu|pl=%zu|pf=%zu|sl=%zu|iv=%zu|fp=%zu|ph=%zu|fh=%zu|at=%zu",
            sizeof(HotReloadHostContext), sizeof(TurboConfig), sizeof(TurboStats),
            sizeof(TurboWorkerPool), sizeof(ParallelForPool), sizeof(VirtualTileSlabPool),
            sizeof(InvalidateRectCoalescer), sizeof(TurboFeaturesPanel), sizeof(CspNativePaletteHost),
            sizeof(RunningFileHistoryEngine), sizeof(AutoToolSwitcher)
        );
        wchar_t gen0_sig[256]{};
        if (GetEnvironmentVariableW(L"_CSPTURBO_GEN0_ABI_SIZES", gen0_sig, 256) > 0) {
            if (std::wcscmp(gen0_sig, cur_sig) != 0) {
                if (ctx->fn_log_init) {
                    char msg[512]{};
                    std::snprintf(msg, sizeof(msg),
                                  "[CSP-Turbo Hot-Reload] REFUSED (ABI layout changed vs Gen 0; restart CSP to apply): gen0=%ls new=%ls",
                                  gen0_sig, cur_sig);
                    ctx->fn_log_init(msg);
                }
                return -10;
            }
        } else {
            // Live session booted before this guard existed; stamp current layout for subsequent gens.
            SetEnvironmentVariableW(L"_CSPTURBO_GEN0_ABI_SIZES", cur_sig);
        }
    }

    // Pin this hot-reloaded generation permanently (never unmapped while CSP runs -> zero unhook race!)
    HMODULE self_pin = nullptr;
    GetModuleHandleExW(
        GET_MODULE_HANDLE_EX_FLAG_PIN | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
        reinterpret_cast<LPCWSTR>(&hot_attach_impl),
        &self_pin
    );

    g_is_hot_child      = true;
    g_my_generation     = ctx->generation;
    g_hot_pool          = ctx->hook_pool;
    g_host_log_init_fn  = ctx->fn_log_init;
    g_p_cfg             = reinterpret_cast<TurboConfig*>(ctx->shared_cfg);
    g_p_stats           = reinterpret_cast<TurboStats*>(ctx->shared_stats);
    g_p_live_enabled    = reinterpret_cast<std::atomic<bool>*>(ctx->shared_live_enabled);
    g_p_pool            = reinterpret_cast<TurboWorkerPool*>(ctx->shared_pool);
    g_p_pfor_pool       = reinterpret_cast<ParallelForPool*>(ctx->shared_pfor_pool);
    g_p_slab_pool       = reinterpret_cast<VirtualTileSlabPool*>(ctx->shared_slab_pool);
    g_p_inv_coalescer   = reinterpret_cast<InvalidateRectCoalescer*>(ctx->shared_inv_coalescer);
    g_p_features_panel  = reinterpret_cast<TurboFeaturesPanel*>(ctx->shared_features_panel);
    g_p_file_history    = reinterpret_cast<RunningFileHistoryEngine*>(ctx->shared_file_history);
    g_p_auto_tool       = reinterpret_cast<AutoToolSwitcher*>(ctx->shared_auto_tool);
    g_ui_panel_msg_hwnd.store(ctx->ui_msg_hwnd, std::memory_order_release);
    g_ui_tid.store(ctx->ui_tid, std::memory_order_relaxed);
    if (ctx->ui_tid != 0u) {
        g_canvas_blit_tid.store(ctx->ui_tid, std::memory_order_relaxed);
    }
    if (const uintptr_t mh = static_cast<uintptr_t>(g_stats.main_hwnd_seen.load(std::memory_order_relaxed));
        mh != 0u && IsWindow(reinterpret_cast<HWND>(mh))) {
        g_canvas_last_blit_hwnd.store(mh, std::memory_order_relaxed);
    }

    HMODULE hMain = GetModuleHandleW(nullptr);
    uint8_t* base = ctx->exe_base;
    g_exe_base    = reinterpret_cast<uint64_t>(base);

    // Sync config from INI BEFORE begin_session so verify_host_sha256 / auto_resolve_new_version are current!
    g_cfg     = load_config(resolve_ini_path());
    g_cfg_ext = load_config_ext(resolve_ini_path());
    g_cfg.feature_turbo_prefs_ui = false;
    // Gen N handles customizable turbo_toggle_hotkey directly on the UI thread; zero toggle_vk so Gen 0's legacy poller doesn't double-toggle!
    g_cfg.toggle_vk = 0;

    // v3.7.0: Load CspSymbolTable + runtime PE/RTTI symbols FIRST before ANY engine *.init(base) or hot_upgrade_wndproc!
    if (!VersionAndTraceManager::begin_session(
            kTurboVersionStr, g_my_generation, resolve_ini_path(),
            g_cfg.verify_host_sha256, true, &log_init)) {
        return 0;
    }
    InlineHookX64::set_trace_callbacks(
        &VersionAndTraceManager::on_before_hook_install,
        &VersionAndTraceManager::on_hook_install_result
    );

    init_turbo_luts();
    boost_csp_process_priority_if_normal();
    g_fast_canvas_pool.init(g_cfg.parallel_for_threads);
    fg_timer_refresh_throttled(true);
    g_ui_cache.init(base);
    g_sqlite_turbo.init(base);
    g_dyncast_cache.init(base);
    g_gdi_text_cache.init(base);
    g_gdi_measure_cache.init(base);
    g_win_pt_cache.init();
    g_drag_coalescer.init();
    g_comp_cache.init(base, g_cfg.composite_cache_mb);
    g_schema_fast_skip.init(base);
    {
        uint64_t sm_rva = g_sym_table.global_rva("SwapManager::Global");
        if (sm_rva == 0ULL && !g_sym_table.map_loaded()) sm_rva = CspMemPressureMonitor::kRvaSwapMgrSingleton;
        g_mem_pressure.init(base, sm_rva);
        g_swap_io_coalesce.init(
            base,
            g_sym_table.helper_fn<SwapViewReadFn>("SwapView::Read"),
            g_sym_table.helper_fn<SwapViewWriteFn>("SwapView::Write")
        );
        enforce_mem_pressure(true);
    }
    g_viewport_nearest.init(base);
    g_fn_tb_unlock = g_sym_table.helper_fn<void(__fastcall*)(void*)>("TileHandle::Unlock");
    g_fn_rw_unlock = g_sym_table.helper_fn<void(__fastcall*)(void*)>("ScopedLock::Unlock");
    g_smooth_viewport.init(base, g_inv_coalescer.paint_epoch_ptr());
    g_smooth_viewport.set_pacer_target(ctx->ui_msg_hwnd, ctx->ui_tid);
    g_canvas_mt.init(base);
    g_screen_blit_mt.init(base);
    g_d3d11_presenter.init(base);
    g_playback_scrub.init(base);
    g_playback_scrub.bind_temp_loop_query(&query_temp_loop_for_scrub);
    g_playback_scrub.bind_timeline_exclude_rect(&query_timeline_layout_rect_for_scrub);
    g_redo_recovery.init(base);
    g_redo_recovery.bind_live_ext_ptr(&g_cfg_ext);
    g_redo_recovery.bind_active_model_query(&query_live_active_canvas_model_for_redo_seh);
    g_temp_loop.init(base, &g_playback_scrub);
    g_temp_loop.bind_active_canvas_query(&query_live_active_canvas_model_for_redo_seh);
    init_timeline_gpu(base);
    g_cmdbar_groups.init(base);
    g_cmdbar_groups.bind_callbacks(&on_cmdbar_hud_toast, &on_cmdbar_chime, nullptr);
    g_brush_size_lock.init(base);
    g_vertical_panel_dock.init(reinterpret_cast<uintptr_t>(base), paths::data_dir());
    g_vertical_panel_dock.set_min_pane_width(g_cfg_ext.vertical_panel_dock_min_width);
    g_layer_select_popup.init(base);
    TurboFeaturesPanel::set_redo_recovery_hooks(&on_ui_redo_recover, &on_ui_redo_status);
    TurboFeaturesPanel::set_temp_loop_hooks(&on_ui_temp_loop_toggle, &on_ui_temp_loop_status);
    TurboFeaturesPanel::set_cmdbar_groups_hooks(&on_ui_cmdbar_open_menu, &on_ui_cmdbar_status);
    TurboFeaturesPanel::set_brush_size_lock_hooks(&on_ui_brush_lock_toggle, &on_ui_brush_lock_unlock_all, &on_ui_brush_lock_status);
    TurboFeaturesPanel::set_refresh_canvas_hook(&trigger_canvas_render_refresh);
    TurboFeaturesPanel::set_expanded_actions_hooks(
        &on_ui_exp_actions_studio, &on_ui_exp_actions_record, &on_ui_exp_actions_run, &on_ui_exp_actions_status);
    TurboFeaturesPanel::set_expanded_actions_my_list_hook(&on_ui_exp_actions_my_list);
    {
        const auto cbs = make_expanded_action_custom_cbs();
        g_expanded_actions.init(base, &g_orig_select_subtool, &cbs);
        g_expanded_actions.set_toast_enabled(g_cfg_ext.expanded_actions_toast);
    }
    g_prefs_ui.init(base, &g_auto_tool, &g_file_history, &commit_prefs_from_ui, &open_features_panel_from_prefs);
    g_extchunk_cache.init(base);
    g_offscreen_scan.init(base);
    g_area_resample.init(base);
    g_bilinear_resample.init(base);
    g_bicubic_resample.init(base);
    g_resample_rect.init(base);
    g_gpu_bicubic.configure(g_cfg_ext.gpu_resample_adapter_idx, g_cfg_ext.gpu_resample_vram_mb);
    g_gpu_playback.set_materialize_ctx_hooks(gp::MatCtxHooks{ &e82_mat_ctx_enter, &e82_mat_ctx_leave }, &e82_sandbox_log);
    g_gpu_playback.set_window_invalidate_fn(&e82_invalidate_main_window);
    g_gpu_playback.init(&g_gpu_bicubic.epoch_table);
    g_gpu_playback.configure(
        g_cfg.enabled && g_cfg_ext.exp_gpu_playback,
        g_cfg_ext.gpu_playback_vram_mb,
        g_cfg_ext.gpu_playback_first_frame_ms,
        g_d3d11_presenter,
        g_cfg_ext.gpu_playback_feature_mask,
        g_cfg_ext.gpu_playback_lut_vram_mb,
        g_cfg_ext.gpu_playback_mat_budget_ms
    );
    g_macro_3d.init(base);
    g_render3d_cache.init(base, 512u);
    g_unpremul_3d.init(base);
    g_smart_fill.init(base);
    g_smart_fill.on_settings_changed(
        g_cfg.enabled && g_cfg.feature_smart_fill && g_cfg_ext.exp_smart_fill_retro_unfill,
        g_cfg_ext.smart_fill_gap_suggestions != 0u
    );
    g_brush_merge_turbo.init(base);
    g_mipmap_turbo.init(base);
    g_tl_ui_turbo.init(base);
    g_cel_label_cache.init(base);
    g_vp_bilinear_scanline.init(base);
    g_vp_areabox_scanline.init(base);
    g_vp_areabox_downscale.init(base);
    g_wt_prox_guard.init(base, rb_now_us());
    g_fn_show_window_tail = g_sym_table.helper_fn<ShowWindowTailFn>("ShowWindowInner::Tail");
    g_fn_lock_seek        = g_sym_table.helper_fn<LockSeekFn>("TileAcc::Seek");

    // v3.5.14 / v3.7.1: Live hot-upgrade of the docked CSP Turbo window's WndProc AND helper symbols!
    g_features_panel.hot_upgrade_wndproc(&g_cfg, &commit_prefs_from_ui, &request_hot_reload_from_ui);
    g_auto_tool.hot_upgrade_wndproc(base, &g_orig_select_subtool, &log_init);
    g_expanded_actions.rebind_palette_symbols(base);
    g_file_history.update_config(g_cfg);
    g_file_history.rebind_palette_symbols(base);
    g_redo_recovery.rebind_palette_symbols(base);
    g_file_history.mark_session_running_fast();

    // Seed active canvas model & timeline immediately on hot-reload (UI thread) so CompositeTileCache
    // and RedoRecoveryEngine start live on the very first frame without waiting for an edit or playback!
    seed_live_canvas_model_for_redo_seh();

    const int active = install_all_hooks(hMain, base, true);
    VersionAndTraceManager::finish_hook_session_summary(active);
    g_active_engines_count  = active;
    ctx->out_callbacks      = make_this_gen_callbacks();
    ctx->out_active_engines = active;
    g_applied_ui_live_state   = g_live_enabled.load(std::memory_order_acquire);
    g_applied_ui_toggle_count = g_stats.toggle_count.load(std::memory_order_acquire);
    if (!g_applied_ui_live_state) {
        // If CSP was already toggled to Stock Mode before hot-reload, ensure all Gen N overlays & Command Bar are reverted!
        sync_all_ui_features_for_state_on_ui_thread(false, false);
    } else if (g_cfg.enabled && g_cfg_ext.exp_brush_size_lock) {
        // Immediately reserve right-of-slider slot & paint padlock on an already-selected expandable brush.
        g_brush_size_lock.on_settings_changed(true);
    }
    if (const uint32_t healed = g_vertical_panel_dock.recover_orphaned_palettes_ui_thread(); healed > 0) {
        char hmsg[160]{};
        std::snprintf(hmsg, sizeof(hmsg),
            "[CSP-Turbo] VerticalPanelDock self-healed %u orphaned/degenerate palette(s) on hot-reload.", healed);
        log_init(hmsg);
    }
    g_autobench.start(make_autobench_callbacks());
    if (active > 0) {
        play_turbo_sound(TurboSoundId::HotReloadOk);
    }
    return active;
}

static void on_triglav_shutdown() {
    // Note: CSP invokes TriglavPluginCall(selector=0x102) immediately after plugin capability
    // probing while CSP is still running! Do NOT mark clean_exit=1 here — real clean exits are
    // recorded by on_process_atexit(), WM_ENDSESSION, and DLL_PROCESS_DETACH.
}

static void comp_host_detach_under_loader_lock() noexcept {
    // P0-3 step 5: gen_cb_on_deactivate / Stock Mode should already have emptied the host on the UI thread.
    if (g_composition_host.any_layer_mounted() || g_composition_host.target_count() != 0u) {
        OutputDebugStringA("csp_turbo: CompositionHost not empty at DLL_PROCESS_DETACH; releasing without Commit\n");
    }
    g_composition_host.unmount_all(/*under_loader_lock=*/true);
}

static void on_dll_process_detach(bool process_terminating) {
    // I-TEARDOWN: static destructors that run after this point must not call into D3D11 under the loader lock.
    gp::g_vram_process_detaching.store(true, std::memory_order_release);
    if (process_terminating) g_composition_host.mark_process_detaching();
    VersionAndTraceManager::uninstall_crash_handlers();
    if (!process_terminating && g_ux_ms_dispose_slot && g_orig_ux_ms_dispose) {
        patch_ux_ms_dispose_slot(g_ux_ms_dispose_slot, reinterpret_cast<void*>(g_orig_ux_ms_dispose));
        g_ux_ms_dispose_slot = nullptr;
    }
    if (g_is_hot_child) {
        g_wave_b_deactivated.store(true, std::memory_order_release);
        fg_timer_set(false);
        g_fast_canvas_pool.shutdown(process_terminating);
    g_resample_pool.shutdown(process_terminating);
        g_drag_coalescer.shutdown(process_terminating);
        g_toolopt_coalescer.shutdown(process_terminating);
        g_smooth_viewport.shutdown(process_terminating);
        if (!process_terminating) {
            stop_turbo_sounds_on_unload();
            g_autobench.stop();
            g_wmpaint_sampler.stop_and_wait();
            g_timeline_gpu.shutdown_under_loader_lock();   // no Commit / no CSP calls under the loader lock
            g_gpu_playback.release_all(g_d3d11_presenter, false);
            comp_host_detach_under_loader_lock();
            g_d3d11_presenter.shutdown(false);
            g_gpu_bicubic.shutdown(false);
            g_guide_layer_cache.clear();
            g_layer_propset_fast.clear_cache();
            g_tl_scroll_cache.release_all();
            flush_wave_b_stats_log(true);
            GlStateShadowTurbo::uninstall();
            g_expanded_actions.shutdown();
            g_smart_fill.commit_and_clear_session(false);
            sf::fill::smart::clearSmartFillScratchPool();
            g_temp_loop.shutdown();
            g_cmdbar_groups.shutdown();
            g_brush_size_lock.shutdown(false);
            g_vertical_panel_dock.shutdown();
            g_layer_select_popup.shutdown(false);
            g_redo_recovery.shutdown_release_all();
            g_file_history.release_generation_preview_resources();
            g_ui_cache.release_all();
            g_comp_cache.clear();
            g_render3d_cache.clear();
            g_render3d_cache.release_tracked_3d_offscreens();
            g_extchunk_cache.clear();
            g_cel_label_cache.clear();
            g_prefs_ui.shutdown();
        }
        return;
    }
    g_wave_b_deactivated.store(true, std::memory_order_release);
    g_stop_flusher.store(true, std::memory_order_relaxed);
    g_profile_cancel.store(true, std::memory_order_relaxed);
    g_file_history.shutdown(process_terminating);
    fg_timer_set(false);
    g_fast_canvas_pool.shutdown(process_terminating);
    g_resample_pool.shutdown(process_terminating);
    g_drag_coalescer.shutdown(process_terminating);
    g_toolopt_coalescer.shutdown(process_terminating);
    g_smooth_viewport.shutdown(process_terminating);
    if (!process_terminating) {
        stop_turbo_sounds_on_unload();
        g_autobench.stop();
        g_wmpaint_sampler.stop_and_wait();
        g_gpu_playback.release_all(g_d3d11_presenter, false);
        comp_host_detach_under_loader_lock();
        g_d3d11_presenter.shutdown(false);
        g_gpu_bicubic.shutdown(false);
        g_guide_layer_cache.clear();
        g_layer_propset_fast.clear_cache();
        g_tl_scroll_cache.release_all();
        g_expanded_actions.shutdown();
        g_temp_loop.shutdown();
        g_cmdbar_groups.shutdown();
        g_brush_size_lock.shutdown(false);
        g_vertical_panel_dock.shutdown();
        g_layer_select_popup.shutdown(false);
        g_redo_recovery.shutdown_release_all();
        flush_wave_b_stats_log(true);
        GlStateShadowTurbo::uninstall();
        playback_release_all();
        g_ui_cache.release_all();
        g_comp_cache.clear();
        g_render3d_cache.clear();
        g_slab_pool.drain();
        g_extchunk_cache.clear();
        g_cel_label_cache.clear();
        g_features_panel.shutdown();
        if (HWND mh = g_ui_panel_msg_hwnd.exchange(nullptr, std::memory_order_acq_rel)) {
            if (IsWindow(mh)) DestroyWindow(mh);
        }
        g_prefs_ui.shutdown();
        g_auto_tool.shutdown();
    }
}

#undef g_cfg
#undef g_cfg_ext
#undef g_stats
#undef g_live_enabled
#undef g_pool
#undef g_pfor_pool
#undef g_inv_coalescer
#undef g_slab_pool
#undef g_auto_tool
#undef g_file_history
#undef g_features_panel

} // namespace csp_turbo

extern "C" __declspec(dllexport) int __cdecl CspTurboHotAttach(csp_turbo::HotReloadHostContext* ctx) {
    return csp_turbo::hot_attach_impl(ctx);
}

extern "C" __declspec(dllexport) void TriglavPluginCall(
    int* result,
    void* /*data*/,
    int selector,
    void* /*server*/
) {
    if (selector == 0x101) {
        csp_turbo::initialize_once();
    } else if (selector == 0x102) {
        csp_turbo::on_triglav_shutdown();
    }
    if (result) *result = 0;
}

BOOL APIENTRY DllMain(HMODULE /*hModule*/, DWORD ul_reason_for_call, LPVOID lpReserved) {
    if (ul_reason_for_call == DLL_PROCESS_DETACH) {
        csp_turbo::on_dll_process_detach(lpReserved != nullptr);
    }
    return TRUE;
}
