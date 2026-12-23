#pragma once
// ============================================================================
// Brush stroke guard: was a stroke begun for the brush packet that just arrived?
//
// Clip Studio Paint keeps the strokes of all brush tools in one shared pool. MouseDown trims the pool to
// the number of ruler lines and begins every entry; ending or cancelling a stroke nulls the entry's
// vector stroke. MouseDrag never checks that, so a drag without a begun stroke crashes in AppendNode.
// This header answers the question from memory alone. What to do with the answer is decided in
// ShiftLinePressureEngine::route_brush_drag / route_brush_up.
// ============================================================================

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace csp_turbo {

// Verified in CSP 5.2.1.0 (CLIPStudioPaint.exe SHA-256 7bc7853a...).
struct BrushStrokeOffsets {
    static constexpr uint64_t kRvaPoolPtr          = 0x600BD80; // std::vector<shared_ptr<PWBrushToolStroke>>*
    static constexpr uint64_t kRvaPredictedPoolPtr = 0x600BD88; // the same for predicted (preview) strokes
    static constexpr size_t   kPoolEntrySize       = 0x10;      // sizeof(shared_ptr)
    static constexpr size_t   kStrokeVector        = 0x18;      // PWVectorStroke*: set by begin 0x32691D3, nulled by end 0x326987E

    static constexpr size_t   kEvToolCtx           = 0x00;
    static constexpr size_t   kEvCanvasView        = 0x10;
    static constexpr size_t   kEvCanvasModel       = 0x20;
    static constexpr size_t   kEvIsPredicted       = 0xC0;

    static constexpr size_t   kToolInputFilter     = 0x70;  // when set, points come from this object and not from the packet
    static constexpr size_t   kToolHasPredicted    = 0x198;
    static constexpr size_t   kToolShapeMode       = 0x268; // hold-to-shape state, 2..5 = a finished stroke is being shaped
    static constexpr size_t   kToolShapeOn         = 0x278; // copy of kCtxShapeOn; MouseDrag refreshes it first (0x326B69C)

    static constexpr size_t   kCtxDrawKind         = 0x3CC; // 2 = predicted drags draw nothing (0x3006F27)
    static constexpr size_t   kCtxShapeOn          = 0x3FC;
};

// Machine code that uses the addresses and offsets above. They are only trusted when every site matches, so
// another Clip Studio version turns the guard off instead of making it read a wrong address.
struct BrushStrokeSite {
    uint32_t rva;
    uint8_t  len;
    uint8_t  bytes[16];
};
inline constexpr BrushStrokeSite kBrushStrokeSites[] = {
    { 0x3006BB9u,  7, { 0x48, 0x8B, 0x0D, 0xC0, 0x51, 0x00, 0x03 } },                   // MouseDrag: rcx = pool
    { 0x3006BC7u, 11, { 0x48, 0x8B, 0x41, 0x08, 0x48, 0x2B, 0x01, 0x48, 0xC1, 0xF8, 0x04 } }, // entries = (end - begin) / 16
    { 0x3006F47u,  7, { 0x48, 0x8B, 0x15, 0x3A, 0x4E, 0x00, 0x03 } },                   // MouseDrag: rdx = predicted pool
    { 0x3006C8Eu,  4, { 0x49, 0x8B, 0x4F, 0x70 } },                                     // MouseDrag: tool+70h
    { 0x30072D2u,  8, { 0x48, 0x8B, 0xCB, 0xE8, 0xB6, 0x19, 0x26, 0x00 } },             // MouseDrag: add a point to the stroke
    { 0x3268E6Fu,  9, { 0x48, 0x8B, 0x4B, 0x18, 0xE8, 0x28, 0x82, 0x1A, 0xFF } },       // add point: AppendNode(stroke+18h)
    { 0x326987Eu,  4, { 0x48, 0x89, 0x75, 0x18 } },                                     // end stroke: stroke+18h = null
    { 0x3008C70u, 14, { 0x48, 0x8B, 0x0D, 0x09, 0x31, 0x00, 0x03, 0x48, 0x8B, 0x01, 0x48, 0x8B, 0x04, 0x02 } }, // MouseUp: pool
    { 0x326B69Cu,  7, { 0x8B, 0x44, 0x24, 0x7C, 0x89, 0x47, 0x10 } },                   // tool+278h = tool context+3FCh
};

enum class BrushPacket : uint8_t { None = 0, Drag = 1, Up = 2 };

// Why a held-back Shift press ended without a stroke.
enum class LostPressCause : uint32_t {
    None = 0,
    OtherTool,
    OtherCanvas,
    SettingsChanged,
    CanvasClosed,
    ReplayFailed,
    NoMouseUp, // the next press came first (focus lost, for example)
    Count
};

inline const char* lost_press_cause_name(LostPressCause c) noexcept {
    switch (c) {
        case LostPressCause::OtherTool:       return "tool";
        case LostPressCause::OtherCanvas:     return "canvas";
        case LostPressCause::SettingsChanged: return "settings";
        case LostPressCause::CanvasClosed:    return "canvas_closed";
        case LostPressCause::ReplayFailed:    return "replay_failed";
        case LostPressCause::NoMouseUp:       return "no_mouse_up";
        default:                              return "none";
    }
}

struct BrushStrokeCheck {
    bool     missing    = false; // certain: Clip Studio would work on a stroke that was never begun
    bool     known      = false; // the pool was read
    bool     has_filter = false; // tool+70h
    bool     predicted  = false;
    int32_t  shape_mode = 0;
    uint32_t entries    = 0;
    uint32_t begun      = 0;
};

namespace detail {

template <class T>
inline T read_at(const void* base, size_t off) noexcept { // only called inside __try
    T v;
    std::memcpy(&v, static_cast<const uint8_t*>(base) + off, sizeof(T));
    return v;
}

inline bool brush_stroke_sites_match_seh(const uint8_t* exe_base) noexcept {
    if (!exe_base) return false;
    __try {
        for (const BrushStrokeSite& s : kBrushStrokeSites) {
            if (std::memcmp(exe_base + s.rva, s.bytes, s.len) != 0) return false;
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// `pool_ptr` / `predicted_ptr` are the addresses of the two globals. Everything that cannot be read, and an
// empty pool, means "unknown": missing stays false and the packet goes to Clip Studio as before.
inline BrushStrokeCheck check_brush_stroke_seh(
    BrushPacket packet,
    const void* tool,
    const void* ev,
    uintptr_t   pool_ptr,
    uintptr_t   predicted_ptr
) noexcept {
    using O = BrushStrokeOffsets;
    constexpr size_t kMaxEntries = 1024; // far above any ruler; more means that this is not the pool
    BrushStrokeCheck r{};
    if (!tool || !ev || !pool_ptr || !predicted_ptr) return r;
    __try {
        const void* tool_ctx = read_at<const void*>(ev, O::kEvToolCtx);
        if (!tool_ctx || !read_at<const void*>(ev, O::kEvCanvasView)) return r; // Clip Studio returns by itself
        r.shape_mode = read_at<int32_t>(tool, O::kToolShapeMode);
        r.has_filter = read_at<const void*>(tool, O::kToolInputFilter) != nullptr;
        r.predicted  = packet == BrushPacket::Drag && read_at<int32_t>(ev, O::kEvIsPredicted) != 0;

        // Hold-to-shape works on a stroke that has already ended, so an ended stroke is normal there. MouseDrag
        // asks the tool context for the current setting, MouseUp uses the tool's copy of it.
        const int32_t shape_on = packet == BrushPacket::Drag ? read_at<int32_t>(tool_ctx, O::kCtxShapeOn)
                                                             : read_at<int32_t>(tool, O::kToolShapeOn);
        if (shape_on != 0 && r.shape_mode >= 2 && r.shape_mode <= 5) return r;

        if (packet == BrushPacket::Up && !read_at<const void*>(ev, O::kEvCanvasModel)) return r;
        // Predicted drags that Clip Studio drops before it touches a stroke.
        if (r.predicted && (read_at<int32_t>(tool, O::kToolHasPredicted) == 0 || r.has_filter ||
                            read_at<int32_t>(tool_ctx, O::kCtxDrawKind) == 2)) {
            return r;
        }

        const void* pool = read_at<const void*>(reinterpret_cast<const void*>(pool_ptr), 0);
        if (!pool) return r;
        uintptr_t beg = read_at<uintptr_t>(pool, 0);
        uintptr_t end = read_at<uintptr_t>(pool, 8);
        if (end < beg) return r;
        size_t n = (end - beg) / O::kPoolEntrySize;
        if (r.predicted) {
            // The loop counts the entries of the normal pool and works on those of the predicted one.
            pool = read_at<const void*>(reinterpret_cast<const void*>(predicted_ptr), 0);
            if (!pool) return r;
            beg = read_at<uintptr_t>(pool, 0);
            end = read_at<uintptr_t>(pool, 8);
            if (end < beg) return r;
            n = std::min<size_t>(n, (end - beg) / O::kPoolEntrySize);
        }
        if (n == 0 || n > kMaxEntries) return r;

        uint32_t entries = 0, begun = 0;
        for (size_t i = 0; i < n; ++i) {
            const void* stroke = read_at<const void*>(reinterpret_cast<const void*>(beg), i * O::kPoolEntrySize);
            if (!stroke && r.predicted) continue; // skipped by Clip Studio
            ++entries;
            if (stroke && read_at<const void*>(stroke, O::kStrokeVector)) ++begun;
        }
        r.entries = entries;
        r.begun   = begun;
        r.known   = true;
        if (packet == BrushPacket::Drag && !r.has_filter) {
            r.missing = begun < entries; // the loop adds a point to every entry: one null is a certain crash
        } else {
            // With a filter there may be no point to add yet, and MouseUp has strokes to finish as long as one
            // is begun, so only "nothing was begun at all" is certain.
            r.missing = entries > 0 && begun == 0;
        }
        return r;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return BrushStrokeCheck{};
    }
}

} // namespace detail
} // namespace csp_turbo
