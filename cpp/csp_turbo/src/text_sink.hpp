#pragma once
// TextSink: one printf-style emitter that can write to a FILE* (the on-disk stats logs) or to memory (the
// Bug Reports & Logs recorder). Leaf header: <windows.h> and the C++ standard library only.
//
// Byte-identical contract: tsink_printf over make_file_sink(f) produces exactly the bytes std::fprintf(f, ...)
// would (same vsnprintf formatting, written with fwrite on the same text-mode stream).

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <string>

namespace csp_turbo {

struct TextSink {
    void (*write)(void* ctx, const char* data, size_t n) noexcept = nullptr;
    void*  ctx     = nullptr;
    bool   to_file = false;     // true only for the FILE* sink; gates flush side effects in the emitters
};

inline void tsink_vprintf(TextSink& s, const char* fmt, va_list ap) noexcept {
    if (!s.write || !fmt) return;
    char stack_buf[4096];
    va_list ap2;
    va_copy(ap2, ap);
    const int n = std::vsnprintf(stack_buf, sizeof(stack_buf), fmt, ap2);
    va_end(ap2);
    if (n < 0) return;
    if (static_cast<size_t>(n) < sizeof(stack_buf)) {
        s.write(s.ctx, stack_buf, static_cast<size_t>(n));
        return;
    }
    // Longer than 4 KiB: format once more into a heap buffer of the exact size.
    std::string big;
    try {
        big.resize(static_cast<size_t>(n) + 1u);
    } catch (...) {
        s.write(s.ctx, stack_buf, sizeof(stack_buf) - 1u);
        return;
    }
    va_list ap3;
    va_copy(ap3, ap);
    const int n2 = std::vsnprintf(&big[0], big.size(), fmt, ap3);
    va_end(ap3);
    if (n2 > 0) s.write(s.ctx, &big[0], static_cast<size_t>(std::min(n2, n)));
}

inline void tsink_printf(TextSink& s, _Printf_format_string_ const char* fmt, ...) noexcept {
    va_list ap;
    va_start(ap, fmt);
    tsink_vprintf(s, fmt, ap);
    va_end(ap);
}

inline TextSink make_file_sink(FILE* f) noexcept {
    TextSink s{};
    s.ctx     = f;
    s.to_file = true;
    s.write   = [](void* ctx, const char* data, size_t n) noexcept {
        if (ctx && data && n) std::fwrite(data, 1, n, static_cast<FILE*>(ctx));
    };
    return s;
}

// Appends to `out` until `cap_bytes` is reached; the rest of a write that would cross the cap is dropped.
struct StringSinkCtx {
    std::string* out = nullptr;
    size_t       cap = 0;
    bool         capped = false;
};

inline TextSink make_string_sink(StringSinkCtx& ctx) noexcept {
    TextSink s{};
    s.ctx     = &ctx;
    s.to_file = false;
    s.write   = [](void* c, const char* data, size_t n) noexcept {
        auto* sc = static_cast<StringSinkCtx*>(c);
        if (!sc || !sc->out || !data || !n) return;
        const size_t have = sc->out->size();
        if (have >= sc->cap) { sc->capped = true; return; }
        const size_t take = std::min(n, sc->cap - have);
        if (take < n) sc->capped = true;
        try { sc->out->append(data, take); } catch (...) { sc->capped = true; }
    };
    return s;
}

// Keeps only lines whose start matches one of `prefixes`; line-buffered; writes into a fixed caller buffer.
// A line longer than `line` is dropped whole and flags `truncated`. A kept line that does not fit in `dst`
// is dropped and flags `truncated` (the slot stays a clean set of whole lines).
struct LineFilterSink {
    char*              dst        = nullptr;
    size_t             cap        = 0;
    size_t             len        = 0;
    bool               truncated  = false;
    const char* const* prefixes   = nullptr;
    size_t             n_prefixes = 0;
    char               line[4096]{};
    size_t             line_len   = 0;
    bool               line_overflow = false;

    LineFilterSink(char* d, size_t c, const char* const* p, size_t np) noexcept
        : dst(d), cap(c), prefixes(p), n_prefixes(np) {}

    bool keep(const char* s, size_t n) const noexcept {
        for (size_t i = 0; i < n_prefixes; ++i) {
            const size_t pl = std::strlen(prefixes[i]);
            if (pl <= n && std::memcmp(s, prefixes[i], pl) == 0) return true;
        }
        return false;
    }

    void flush_line() noexcept {
        if (line_overflow) {
            if (keep(line, line_len)) truncated = true;
        } else if (line_len > 0 && keep(line, line_len)) {
            if (len + line_len + 1u <= cap) {
                std::memcpy(dst + len, line, line_len);
                len += line_len;
                dst[len++] = '\n';
            } else {
                truncated = true;
            }
        }
        line_len = 0;
        line_overflow = false;
    }

    void feed(const char* data, size_t n) noexcept {
        for (size_t i = 0; i < n; ++i) {
            const char c = data[i];
            if (c == '\n') { flush_line(); continue; }
            if (line_len < sizeof(line)) line[line_len++] = c;
            else line_overflow = true;
        }
    }

    TextSink sink() noexcept {
        TextSink s{};
        s.ctx     = this;
        s.to_file = false;
        s.write   = [](void* c, const char* data, size_t n) noexcept {
            if (c && data && n) static_cast<LineFilterSink*>(c)->feed(data, n);
        };
        return s;
    }

    void finish() noexcept {
        if (line_len > 0 || line_overflow) flush_line();
    }
};

} // namespace csp_turbo
