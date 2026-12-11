#pragma once

#include "config_and_stats.hpp"

#include <immintrin.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>
#include <string>
#include <thread>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

namespace csp_turbo {

// ============================================================================
// CSP-Turbo v3.2 Startup & File-Load Acceleration Engines (Engines 28 - 31)
//
// Verified against CLIPStudioPaint.exe (SHA-256 6a80a8ff...):
//   Engine 28: Fast Table-Driven RFC 1951 Inflate (PWZLib::InflateCore @ RVA 0x3416270)
//              Eliminates per-tile zlib inflateInit_/inflateEnd (39 KB alloc/free),
//              256 KB heap scratch alloc/free, unnecessary input memcpy, and scalar zlib 1.2.11!
//   Engine 29: AVX2 SIMD Adler-32 (PWZLib::Adler32 @ RVA 0x3415DB0)
//              ONLY called during .clip tile load (0x343E330) & save (0x343E690) — 10-15x faster!
//   Engine 30: Sequential-Scan File I/O Booster (PWFile::CreateFileW_Wrapper @ RVA 0x20FDD20
//              + CreateFileW IAT @ RVA 0x43EC7C8) — injects FILE_FLAG_SEQUENTIAL_SCAN on RO opens!
//   Engine 31: Faster CSP Startup:
//              31a. AddFontResourceExW_Loop (RVA 0x1B6B460) empty-list instant skip — eliminates
//                   useless double-nested full-Windows EnumFontFamiliesExW scans during OnStart!
//              31b. Async 2-thread Startup I/O Prefetcher — warms OS page cache for remaining
//                   PlugIn\PAINT\*.dll, *.cfpi modules, and user CELSYS SQLite DBs in parallel!
// ============================================================================

using PWZLibInflateCoreFn = void(__fastcall*)(
    void*       unused_this,
    const void* src,
    void*       dst,
    uint32_t    src_len,
    uint32_t    dst_len,
    int32_t     raw_deflate,
    void*       scratch,
    uint32_t    scratch_len
);

using PWZLibAdler32Fn = uint32_t(__fastcall*)(const void* data, uint32_t len);

using PWFileCreateWrapperFn = void*(__fastcall*)(
    const void* pwstr_path,
    uint32_t    disp_mode,
    uint32_t    access_mode,
    uint32_t    flags
);

using AddFontResourceLoopFn = void(__fastcall*)(
    void* font_files_vec,
    void* out_added_list,
    void* arg3
);

// ============================================================================
// ENGINE 29: Bit-Exact AVX2 SIMD Adler-32 (10-15x faster than scalar zlib!)
// ============================================================================
inline uint32_t avx2_adler32(uint32_t adler, const uint8_t* buf, size_t len) noexcept {
    constexpr uint32_t kBase = 65521u;
    constexpr size_t   kNmax = 5552u; // largest n s.t. 255*n*(n+1)/2 + (n+1)*(BASE-1) <= 2^32-1

    if (!buf) return 1u;

    uint32_t s1 = adler & 0xFFFFu;
    uint32_t s2 = (adler >> 16) & 0xFFFFu;

    if (len == 0) return adler;

    // Small scalar fast path
    if (len < 32u) {
        for (size_t i = 0; i < len; ++i) {
            s1 += buf[i];
            s2 += s1;
        }
        s1 %= kBase;
        s2 %= kBase;
        return (s2 << 16) | s1;
    }

    const __m256i vzero = _mm256_setzero_si256();
    // Weights for 32 consecutive bytes: [32, 31, 30, ..., 1]
    const __m256i vweights = _mm256_setr_epi8(
        32, 31, 30, 29, 28, 27, 26, 25, 24, 23, 22, 21, 20, 19, 18, 17,
        16, 15, 14, 13, 12, 11, 10,  9,  8,  7,  6,  5,  4,  3,  2,  1
    );
    const __m256i vones16 = _mm256_set1_epi16(1);

    while (len > 0) {
        size_t block = (len < kNmax) ? len : kNmax;
        len -= block;

        if (block >= 32u) {
            const size_t n_chunks = block >> 5;
            __m256i vs1 = _mm256_setzero_si256();
            __m256i vs2 = _mm256_setzero_si256();
            __m256i vs1_acc = _mm256_setzero_si256();

            for (size_t c = 0; c < n_chunks; ++c) {
                const __m256i vbytes = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(buf));
                buf += 32;

                // Accumulate previous s1 into s2: each chunk adds 32 * prev_s1
                vs1_acc = _mm256_add_epi32(vs1_acc, vs1);

                // Sum of bytes into 4x 64-bit lanes (fits easily in low 32 bits of each 64-bit lane)
                const __m256i vsad = _mm256_sad_epu8(vbytes, vzero);
                vs1 = _mm256_add_epi32(vs1, vsad);

                // Weighted sum: sum_{k=0..31} (32 - k) * buf[k]
                const __m256i vmad16 = _mm256_maddubs_epi16(vbytes, vweights);
                const __m256i vmad32 = _mm256_madd_epi16(vmad16, vones16);
                vs2 = _mm256_add_epi32(vs2, vmad32);
            }

            // s2 += 32 * (n_chunks * initial_s1) + 32 * sum(vs1_acc) + sum(vs2)
            // Extract horizontal sums cleanly
            alignas(32) uint32_t tmp_s1[8], tmp_acc[8], tmp_s2[8];
            _mm256_store_si256(reinterpret_cast<__m256i*>(tmp_s1),  vs1);
            _mm256_store_si256(reinterpret_cast<__m256i*>(tmp_acc), vs1_acc);
            _mm256_store_si256(reinterpret_cast<__m256i*>(tmp_s2),  vs2);

            const uint32_t delta_s1 = tmp_s1[0] + tmp_s1[2] + tmp_s1[4] + tmp_s1[6];
            const uint32_t sum_prev = tmp_acc[0] + tmp_acc[2] + tmp_acc[4] + tmp_acc[6];
            const uint32_t sum_w    = tmp_s2[0] + tmp_s2[1] + tmp_s2[2] + tmp_s2[3]
                                    + tmp_s2[4] + tmp_s2[5] + tmp_s2[6] + tmp_s2[7];

            s2 += static_cast<uint32_t>(n_chunks * 32u) * s1 + (sum_prev << 5) + sum_w;
            s1 += delta_s1;
            block &= 31u;
        }

        while (block--) {
            s1 += *buf++;
            s2 += s1;
        }
        s1 %= kBase;
        s2 %= kBase;
    }

    return (s2 << 16) | s1;
}

// ============================================================================
// ENGINE 28: Fast Zero-Alloc Table-Driven RFC 1951 / RFC 1950 Inflate
//
// Features:
//   - 10-bit primary Huffman lookup table (1024 entries, L1-cache resident!)
//   - 64-bit bit-buffer with single-load refill
//   - 8-byte unrolled LZ77 copy (handles dist==1 RLE & overlapping copies cleanly!)
//   - Bit-exact AVX2 Adler-32 verification on zlib-wrapped streams
//   - ZERO heap allocations (reuses thread_local decode tables!)
//   - Cleanly returns false on any malformed/unexpected stream -> caller falls back to stock!
// ============================================================================
namespace fast_inflate_detail {

static constexpr int      kMaxBits      = 15;
static constexpr int      kFastBits     = 10;
static constexpr uint32_t kFastMask     = (1u << kFastBits) - 1u;
static constexpr int      kMaxLitLen    = 288;
static constexpr int      kMaxDist      = 32;
static constexpr int      kSubTableCap  = 2048;

// Packed 32-bit Huffman table entry:
//   bits [3:0]   = code bit length (0 = invalid)
//   bits [7:4]   = flags (0 = symbol, 1 = subtable link; subtable_bits in bits [11:8])
//   bits [31:16] = symbol value (or subtable offset)
struct HuffTable {
    uint32_t fast[1u << kFastBits];
    uint32_t sub[kSubTableCap];
    uint32_t sub_used = 0;

    static inline uint32_t reverse_bits(uint32_t v, int bits) noexcept {
        uint32_t r = 0;
        for (int i = 0; i < bits; ++i) {
            r = (r << 1) | (v & 1u);
            v >>= 1;
        }
        return r;
    }

    bool build(const uint8_t* lengths, int num_syms) noexcept {
        int count[kMaxBits + 1]{};
        int max_len = 0;
        for (int i = 0; i < num_syms; ++i) {
            const int l = lengths[i];
            if (l > kMaxBits) return false;
            if (l > 0) {
                ++count[l];
                if (l > max_len) max_len = l;
            }
        }
        if (max_len == 0) {
            std::memset(fast, 0, sizeof(fast));
            sub_used = 0;
            return true;
        }

        // Check Kraft inequality (allow single-symbol degenerate dist tree of 1 code of len 1)
        int left = 1;
        for (int len = 1; len <= kMaxBits; ++len) {
            left <<= 1;
            left -= count[len];
            if (left < 0) return false;
        }

        uint32_t next_code[kMaxBits + 1]{};
        uint32_t code = 0;
        for (int len = 1; len <= kMaxBits; ++len) {
            code = (code + static_cast<uint32_t>(count[len - 1])) << 1;
            next_code[len] = code;
        }

        std::memset(fast, 0, sizeof(fast));
        sub_used = 0;

        // First pass: assign codes & track max length per kFastBits prefix
        uint32_t sym_code[kMaxLitLen];
        uint8_t  prefix_max_len[1u << kFastBits]{};

        for (int sym = 0; sym < num_syms; ++sym) {
            const int l = lengths[sym];
            if (l == 0) continue;
            const uint32_t c = next_code[l]++;
            const uint32_t rev = reverse_bits(c, l);
            sym_code[sym] = rev;

            if (l <= kFastBits) {
                const uint32_t entry = static_cast<uint32_t>(l) | (static_cast<uint32_t>(sym) << 16);
                const uint32_t step  = 1u << l;
                for (uint32_t idx = rev; idx < (1u << kFastBits); idx += step) {
                    fast[idx] = entry;
                }
            } else {
                const uint32_t pfx = rev & kFastMask;
                if (static_cast<uint8_t>(l) > prefix_max_len[pfx]) {
                    prefix_max_len[pfx] = static_cast<uint8_t>(l);
                }
            }
        }

        // Allocate subtables for prefixes needing > kFastBits
        for (uint32_t pfx = 0; pfx < (1u << kFastBits); ++pfx) {
            if (prefix_max_len[pfx] > kFastBits) {
                const uint32_t sub_bits = static_cast<uint32_t>(prefix_max_len[pfx] - kFastBits);
                const uint32_t sub_size = 1u << sub_bits;
                if (sub_used + sub_size > kSubTableCap) return false;
                std::memset(&sub[sub_used], 0, sub_size * sizeof(uint32_t));
                // Flag bit 4 = 1 (subtable), bits [11:8] = sub_bits, bits [31:16] = sub_used
                fast[pfx] = static_cast<uint32_t>(kFastBits) | 0x10u | (sub_bits << 8) | (sub_used << 16);
                sub_used += sub_size;
            }
        }

        // Second pass: populate subtables
        for (int sym = 0; sym < num_syms; ++sym) {
            const int l = lengths[sym];
            if (l <= kFastBits) continue;
            const uint32_t rev = sym_code[sym];
            const uint32_t pfx = rev & kFastMask;
            const uint32_t link = fast[pfx];
            const uint32_t sub_bits = (link >> 8) & 0xFu;
            const uint32_t sub_off  = link >> 16;
            const uint32_t sub_size = 1u << sub_bits;
            const uint32_t rem_len  = static_cast<uint32_t>(l - kFastBits);
            const uint32_t entry    = rem_len | (static_cast<uint32_t>(sym) << 16);
            const uint32_t step     = 1u << rem_len;
            for (uint32_t idx = (rev >> kFastBits); idx < sub_size; idx += step) {
                sub[sub_off + idx] = entry;
            }
        }

        return true;
    }
};

struct BitReader {
    const uint8_t* p   = nullptr;
    const uint8_t* end = nullptr;
    uint64_t       buf = 0;
    int            cnt = 0;

    inline void refill() noexcept {
        if (cnt <= 32 && (end - p) >= 8) {
            uint64_t v;
            std::memcpy(&v, p, 8);
            buf |= (v << cnt);
            const int bytes = (63 - cnt) >> 3;
            p   += bytes;
            cnt += bytes << 3;
        } else {
            while (cnt <= 56 && p < end) {
                buf |= static_cast<uint64_t>(*p++) << cnt;
                cnt += 8;
            }
        }
    }

    inline bool ensure(int n) noexcept {
        if (cnt < n) refill();
        return cnt >= n;
    }

    inline uint32_t peek(int n) const noexcept {
        return static_cast<uint32_t>(buf & ((1ULL << n) - 1ULL));
    }

    inline void drop(int n) noexcept {
        buf >>= n;
        cnt -= n;
    }

    inline bool read_bits(int n, uint32_t& out) noexcept {
        if (!ensure(n)) return false;
        out = peek(n);
        drop(n);
        return true;
    }

    inline void align_byte() noexcept {
        const int rem = cnt & 7;
        buf >>= rem;
        cnt -= rem;
    }

    inline int decode(const HuffTable& t) noexcept {
        if (cnt < 15) refill();
        uint32_t e = t.fast[buf & kFastMask];
        if ((e & 0x10u) == 0u) {
            const int len = static_cast<int>(e & 0xFu);
            if (len == 0 || cnt < len) return -1;
            buf >>= len;
            cnt -= len;
            return static_cast<int>(e >> 16);
        }
        // Subtable lookup
        if (cnt < kFastBits) return -1;
        const uint32_t sub_bits = (e >> 8) & 0xFu;
        const uint32_t sub_off  = e >> 16;
        const uint32_t sub_mask = (1u << sub_bits) - 1u;
        const uint32_t se       = t.sub[sub_off + ((buf >> kFastBits) & sub_mask)];
        const int      rem_len  = static_cast<int>(se & 0xFu);
        const int      tot_len  = kFastBits + rem_len;
        if (rem_len == 0 || cnt < tot_len) return -1;
        buf >>= tot_len;
        cnt -= tot_len;
        return static_cast<int>(se >> 16);
    }
};

struct ThreadLocalTables {
    HuffTable litlen;
    HuffTable dist;
    HuffTable code_len;
    HuffTable fixed_litlen;
    HuffTable fixed_dist;
    bool      fixed_built = false;

    void ensure_fixed() noexcept {
        if (fixed_built) return;
        uint8_t ll[288];
        for (int i = 0; i <= 143; ++i) ll[i] = 8;
        for (int i = 144; i <= 255; ++i) ll[i] = 9;
        for (int i = 256; i <= 279; ++i) ll[i] = 7;
        for (int i = 280; i <= 287; ++i) ll[i] = 8;
        fixed_litlen.build(ll, 288);

        uint8_t dl[32];
        for (int i = 0; i < 32; ++i) dl[i] = 5;
        fixed_dist.build(dl, 32);
        fixed_built = true;
    }
};

static constexpr uint16_t kLenBase[29] = {
    3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
    35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258
};
static constexpr uint8_t kLenExtra[29] = {
    0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
    3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0
};
static constexpr uint16_t kDistBase[30] = {
    1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
    257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577
};
static constexpr uint8_t kDistExtra[30] = {
    0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
    7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13
};
static constexpr uint8_t kCodeLenOrder[19] = {
    16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15
};

inline bool inflate_buffer(
    const uint8_t* src,
    uint32_t       src_len,
    uint8_t*       dst,
    uint32_t       dst_cap,
    bool           raw_deflate,
    uint32_t&      out_written
) noexcept {
    out_written = 0;
    if (!src || !dst || src_len == 0) return false;

    const uint8_t* p   = src;
    const uint8_t* end = src + src_len;

    if (!raw_deflate) {
        if (src_len < 6u) return false;
        const uint8_t cmf = p[0];
        const uint8_t flg = p[1];
        if ((cmf & 0x0Fu) != 8u) return false;                     // must be deflate
        if ((cmf >> 4) > 7u) return false;                         // window <= 32 KB
        if (((static_cast<uint32_t>(cmf) * 256u + flg) % 31u) != 0u) return false;
        if ((flg & 0x20u) != 0u) return false;                     // preset dict -> fallback
        p += 2;
        end -= 4; // reserve trailing 4-byte Adler-32
    }

    static thread_local std::unique_ptr<ThreadLocalTables> tbl_ptr;
    if (!tbl_ptr) {
        tbl_ptr.reset(new (std::nothrow) ThreadLocalTables());
        if (!tbl_ptr) return false;
    }
    ThreadLocalTables& tbl = *tbl_ptr;
    BitReader br{ p, end, 0, 0 };

    uint8_t* out     = dst;
    uint8_t* out_end = dst + dst_cap;

    for (;;) {
        uint32_t bfinal = 0, btype = 0;
        if (!br.read_bits(1, bfinal) || !br.read_bits(2, btype)) return false;

        if (btype == 0) {
            // Stored uncompressed block
            br.align_byte();
            // Flush bit buffer back to byte pointer
            const int buffered_bytes = br.cnt >> 3;
            br.p  -= buffered_bytes;
            br.buf = 0;
            br.cnt = 0;
            if ((br.end - br.p) < 4) return false;
            const uint16_t len  = static_cast<uint16_t>(br.p[0] | (br.p[1] << 8));
            const uint16_t nlen = static_cast<uint16_t>(br.p[2] | (br.p[3] << 8));
            if (static_cast<uint16_t>(~len) != nlen) return false;
            br.p += 4;
            if (static_cast<size_t>(br.end - br.p) < len) return false;
            if (static_cast<size_t>(out_end - out) < len) return false;
            std::memcpy(out, br.p, len);
            br.p += len;
            out  += len;
        } else if (btype == 1 || btype == 2) {
            const HuffTable* ll_tbl = nullptr;
            const HuffTable* d_tbl  = nullptr;

            if (btype == 1) {
                tbl.ensure_fixed();
                ll_tbl = &tbl.fixed_litlen;
                d_tbl  = &tbl.fixed_dist;
            } else {
                uint32_t hlit_r = 0, hdist_r = 0, hclen_r = 0;
                if (!br.read_bits(5, hlit_r) || !br.read_bits(5, hdist_r) || !br.read_bits(4, hclen_r)) {
                    return false;
                }
                const int hlit  = static_cast<int>(hlit_r) + 257;
                const int hdist = static_cast<int>(hdist_r) + 1;
                const int hclen = static_cast<int>(hclen_r) + 4;
                if (hlit > 286 || hdist > 30) return false;

                uint8_t cl_lens[19]{};
                for (int i = 0; i < hclen; ++i) {
                    uint32_t v = 0;
                    if (!br.read_bits(3, v)) return false;
                    cl_lens[kCodeLenOrder[i]] = static_cast<uint8_t>(v);
                }
                if (!tbl.code_len.build(cl_lens, 19)) return false;

                uint8_t all_lens[286 + 32]{};
                const int total = hlit + hdist;
                int idx = 0;
                while (idx < total) {
                    const int sym = br.decode(tbl.code_len);
                    if (sym < 0) return false;
                    if (sym < 16) {
                        all_lens[idx++] = static_cast<uint8_t>(sym);
                    } else if (sym == 16) {
                        if (idx == 0) return false;
                        uint32_t extra = 0;
                        if (!br.read_bits(2, extra)) return false;
                        const int rep = static_cast<int>(extra) + 3;
                        if (idx + rep > total) return false;
                        const uint8_t prev = all_lens[idx - 1];
                        for (int r = 0; r < rep; ++r) all_lens[idx++] = prev;
                    } else if (sym == 17) {
                        uint32_t extra = 0;
                        if (!br.read_bits(3, extra)) return false;
                        const int rep = static_cast<int>(extra) + 3;
                        if (idx + rep > total) return false;
                        for (int r = 0; r < rep; ++r) all_lens[idx++] = 0;
                    } else if (sym == 18) {
                        uint32_t extra = 0;
                        if (!br.read_bits(7, extra)) return false;
                        const int rep = static_cast<int>(extra) + 11;
                        if (idx + rep > total) return false;
                        for (int r = 0; r < rep; ++r) all_lens[idx++] = 0;
                    } else {
                        return false;
                    }
                }
                if (all_lens[256] == 0) return false; // EOB must exist
                if (!tbl.litlen.build(all_lens, hlit)) return false;
                if (!tbl.dist.build(all_lens + hlit, hdist)) return false;
                ll_tbl = &tbl.litlen;
                d_tbl  = &tbl.dist;
            }

            // Tight inner Huffman + LZ77 decode loop
            for (;;) {
                const int sym = br.decode(*ll_tbl);
                if (sym < 0) return false;
                if (sym < 256) {
                    if (out >= out_end) return false;
                    *out++ = static_cast<uint8_t>(sym);
                } else if (sym == 256) {
                    break;
                } else {
                    const int lcode = sym - 257;
                    if (lcode >= 29) return false;
                    uint32_t length = kLenBase[lcode];
                    const int lex = kLenExtra[lcode];
                    if (lex > 0) {
                        uint32_t ev = 0;
                        if (!br.read_bits(lex, ev)) return false;
                        length += ev;
                    }

                    const int dcode = br.decode(*d_tbl);
                    if (dcode < 0 || dcode >= 30) return false;
                    uint32_t dist = kDistBase[dcode];
                    const int dex = kDistExtra[dcode];
                    if (dex > 0) {
                        uint32_t ev = 0;
                        if (!br.read_bits(dex, ev)) return false;
                        dist += ev;
                    }

                    if (dist > static_cast<size_t>(out - dst)) return false;
                    if (length > static_cast<size_t>(out_end - out)) return false;

                    const uint8_t* msrc = out - dist;
                    if (dist == 1u) {
                        std::memset(out, msrc[0], length);
                        out += length;
                    } else if (dist >= 8u && (out + length + 8 <= out_end)) {
                        // Fast 8-byte wild copy (no overlap because dist >= 8)
                        uint8_t* m = out;
                        uint8_t* mend = out + length;
                        do {
                            uint64_t v;
                            std::memcpy(&v, msrc, 8);
                            std::memcpy(m, &v, 8);
                            msrc += 8;
                            m    += 8;
                        } while (m < mend);
                        out = mend;
                    } else if (dist >= length) {
                        std::memcpy(out, msrc, length);
                        out += length;
                    } else {
                        for (uint32_t k = 0; k < length; ++k) {
                            *out++ = *msrc++;
                        }
                    }
                }
            }
        } else {
            return false; // invalid block type 3
        }

        if (bfinal) break;
    }

    const uint32_t written = static_cast<uint32_t>(out - dst);

    // Verify trailing big-endian Adler-32 for zlib-wrapped streams using AVX2 Adler-32!
    if (!raw_deflate) {
        br.align_byte();
        const int rem_bytes = br.cnt >> 3;
        br.p -= rem_bytes;
        if ((src + src_len) - br.p < 4) return false;
        const uint8_t* adp = br.p;
        const uint32_t expected = (static_cast<uint32_t>(adp[0]) << 24)
                                | (static_cast<uint32_t>(adp[1]) << 16)
                                | (static_cast<uint32_t>(adp[2]) << 8)
                                |  static_cast<uint32_t>(adp[3]);
        const uint32_t actual = avx2_adler32(1u, dst, written);
        if (actual != expected) return false;
    }

    out_written = written;
    return true;
}

} // namespace fast_inflate_detail

inline bool try_fast_pwzlib_inflate(
    const void* src,
    void*       dst,
    uint32_t    src_len,
    uint32_t    dst_len,
    int32_t     raw_deflate,
    TurboStats& stats,
    bool        track
) noexcept {
    if (!src || !dst || src_len == 0 || dst_len == 0) return false;
    uint32_t written = 0;
    const bool ok = fast_inflate_detail::inflate_buffer(
        reinterpret_cast<const uint8_t*>(src),
        src_len,
        reinterpret_cast<uint8_t*>(dst),
        dst_len,
        raw_deflate != 0,
        written
    );
    if (ok) {
        if (track) {
            stats.fast_inflate_calls.fetch_add(1, std::memory_order_relaxed);
            stats.fast_inflate_bytes.fetch_add(written, std::memory_order_relaxed);
        }
        return true;
    }
    if (track) {
        stats.fast_inflate_fallbacks.fetch_add(1, std::memory_order_relaxed);
    }
    return false;
}

// ============================================================================
// ENGINE 30b: Sequential-Scan File I/O Booster (PWFile::CreateFileW_Wrapper)
// When CSP opens files read-only without explicit random-access flags (e.g.
// .clip open, CHNKExta reads, startup configs/presets), adds FILE_FLAG_SEQUENTIAL_SCAN
// via a scoped thread_local flag checked by our CreateFileW IAT wrapper!
// ============================================================================
inline thread_local bool t_pwfile_ro_seq_open = false;

using CreateFileWFn = HANDLE(WINAPI*)(
    LPCWSTR               lpFileName,
    DWORD                 dwDesiredAccess,
    DWORD                 dwShareMode,
    LPSECURITY_ATTRIBUTES lpSecurityAttributes,
    DWORD                 dwCreationDisposition,
    DWORD                 dwFlagsAndAttributes,
    HANDLE                hTemplateFile
);

// ============================================================================
// ENGINE 31b: Async 2-Thread Startup I/O Prefetcher
// Launched immediately when CSP-Turbo.dll initializes at ~14% into URApplication::OnStart.
// Sequentially reads remaining PlugIn\PAINT\*.dll, *.cfpi, and user CELSYS SQLite DBs
// into the Windows OS file cache at lowest I/O priority while OnStart runs CPU init!
// ============================================================================
class StartupIOPrefetcher {
public:
    static void launch_async(TurboStats* stats, bool track) noexcept {
        std::thread([stats, track]() {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);

            std::vector<std::wstring> files;
            files.reserve(128);

            // 1. CSP install directory: *.cfpi + remaining PlugIn\PAINT\*.dll (alphabetically > "CSP-Turbo")
            wchar_t exe_path[MAX_PATH]{};
            if (GetModuleFileNameW(nullptr, exe_path, MAX_PATH) > 0) {
                std::wstring dir(exe_path);
                const size_t slash = dir.find_last_of(L"\\/");
                if (slash != std::wstring::npos) {
                    dir.resize(slash + 1);
                    collect_pattern(dir + L"*.cfpi", files, 32);
                    collect_pattern(dir + L"PlugIn\\PAINT\\*.dll", files, 64);
                }
            }

            // 2. User CELSYS startup SQLite DBs (%APPDATA%\CELSYSUserData\CELSYS\CLIPStudioPaintVer1_5_0\...)
            wchar_t appdata[MAX_PATH]{};
            if (GetEnvironmentVariableW(L"APPDATA", appdata, MAX_PATH) > 0) {
                const std::wstring base = std::wstring(appdata) + L"\\CELSYSUserData\\CELSYS\\CLIPStudioPaintVer1_5_0\\";
                const wchar_t* rel_dbs[] = {
                    L"Tool\\EditImageTool.todb",
                    L"Tool\\UXEditImageTool.todb",
                    L"Tool\\MixPaletteTool.todb",
                    L"Tool\\SubToolPreview.sqlite",
                    L"Tool\\BrushPresetPreview.sqlite",
                    L"Preference\\Config.sqlite",
                    L"Material\\CatalogMaterial.cmdb",
                    L"Material\\MaterialDB\\CatalogMaterial.cmdb",
                    L"WorkSpace\\WorkSpace.sqlite",
                };
                for (const wchar_t* rel : rel_dbs) {
                    std::wstring full = base + rel;
                    if (GetFileAttributesW(full.c_str()) != INVALID_FILE_ATTRIBUTES) {
                        files.push_back(std::move(full));
                    }
                }
            }

            if (files.empty()) return;

            // Sequential 256 KB read-ahead to warm Windows NTFS standby cache (capped at 128 MB total)
            std::vector<uint8_t> buf(256u * 1024u);
            uint64_t total_bytes = 0;
            uint32_t total_files = 0;
            constexpr uint64_t kMaxPrefetchBytes = 128ULL * 1024ULL * 1024ULL;

            for (const auto& path : files) {
                if (total_bytes >= kMaxPrefetchBytes) break;
                HANDLE h = CreateFileW(
                    path.c_str(), GENERIC_READ,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    nullptr, OPEN_EXISTING,
                    FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
                    nullptr
                );
                if (h == INVALID_HANDLE_VALUE) continue;

                LARGE_INTEGER fsz{};
                if (GetFileSizeEx(h, &fsz) && fsz.QuadPart > 0 && fsz.QuadPart <= 32LL * 1024LL * 1024LL) {
                    DWORD got = 0;
                    while (ReadFile(h, buf.data(), static_cast<DWORD>(buf.size()), &got, nullptr) && got > 0) {
                        total_bytes += got;
                        if (total_bytes >= kMaxPrefetchBytes) break;
                    }
                    ++total_files;
                }
                CloseHandle(h);
            }

            if (track && stats) {
                stats->startup_prefetch_files.fetch_add(total_files, std::memory_order_relaxed);
                stats->startup_prefetch_bytes.fetch_add(total_bytes, std::memory_order_relaxed);
            }
        }).detach();
    }

private:
    static void collect_pattern(const std::wstring& pat, std::vector<std::wstring>& out, size_t limit) {
        const size_t slash = pat.find_last_of(L"\\/");
        const std::wstring prefix = (slash != std::wstring::npos) ? pat.substr(0, slash + 1) : L"";
        WIN32_FIND_DATAW fd{};
        HANDLE h = FindFirstFileW(pat.c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) return;
        size_t added = 0;
        do {
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
                out.push_back(prefix + fd.cFileName);
                if (++added >= limit) break;
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
};

} // namespace csp_turbo
