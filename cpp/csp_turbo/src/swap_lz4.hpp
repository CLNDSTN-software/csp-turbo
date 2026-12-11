#pragma once

#include <cstdint>
#include <cstring>
#include <intrin.h>
#include <memory>
#include <new>

namespace csp_turbo {

// Ultra-fast, zero-dependency LZ4 block codec for CSP's ephemeral in-memory swap tiles
// (PWZLibSwapCompressor @ 0x14345CF00 / 0x14345CF90 -> PWSwapCompressedMemoryAllocator ONLY).
//
// Framing inside CSP's swap buffer (100% compatible with CSP's 4-byte length prefix!):
//   bytes [0..3]  : uint32_t payload_len = 8 + lz4_len  (little-endian; total size = 4 + payload_len)
//   bytes [4..7]  : uint32_t magic = 0x54345A4C ("LZ4T")
//                   NOTE: Standard zlib streams ALWAYS have (byte[4] & 0x0F) == 0x08 (deflate CM=8),
//                   whereas 'L' = 0x4C has low nibble 0x0C != 0x08 -> ZERO collision possible!
//   bytes [8..11] : uint32_t raw_uncompressed_len
//   bytes [12..]  : raw LZ4 block payload
static constexpr uint32_t kSwapLz4Magic   = 0x54345A4Cu; // "LZ4T"
static constexpr uint32_t kSwapLz4Header  = 12u;

static __forceinline uint32_t lz4_read32(const uint8_t* p) {
    uint32_t v;
    std::memcpy(&v, p, 4);
    return v;
}

static __forceinline void lz4_write16(uint8_t* p, uint16_t v) {
    std::memcpy(p, &v, 2);
}

static __forceinline uint16_t lz4_read16(const uint8_t* p) {
    uint16_t v;
    std::memcpy(&v, p, 2);
    return v;
}

static __forceinline uint32_t lz4_hash4(uint32_t seq) {
    // 14-bit hash -> 16384-entry uint32_t table (64 KiB, fits cleanly in L1/L2, zero heap alloc!)
    return (seq * 2654435761u) >> (32u - 14u);
}

// Fast LZ4 block compressor. Returns compressed byte count (>0), or 0 if output would exceed dst_cap.
// Uses a thread-local 64 KiB hash table (zero malloc/free per tile!).
inline uint32_t lz4_compress_block(
    const uint8_t* __restrict src,
    uint32_t src_len,
    uint8_t* __restrict dst,
    uint32_t dst_cap
) {
    if (src_len == 0 || dst_cap == 0) return 0;

    static constexpr uint32_t kHashSize = 1u << 14;
    static constexpr uint32_t kMinMatch = 4u;
    static constexpr uint32_t kMfLimit  = 12u;
    static constexpr uint32_t kLastLit  = 5u;

    static thread_local std::unique_ptr<uint32_t[]> hash_table_ptr;
    if (!hash_table_ptr) {
        hash_table_ptr.reset(new (std::nothrow) uint32_t[kHashSize]{});
        if (!hash_table_ptr) return 0;
    }
    uint32_t* const hash_table = hash_table_ptr.get();
    // Reset hash table with a rolling epoch or zero? Actually for <= 1.25 MB tiles,
    // we can store exact offset + validate match bytes directly (no stale match can pass memcmp!),
    // as long as we check ref < ip and ip - ref <= 65535 and ref >= src!
    // Wait: to avoid uninitialized offsets in [0..src_len) pointing inside src on first call,
    // checking `ref_off < cur_off` and comparing bytes is ALREADY 100% safe and deterministic
    // even without zeroing! Let's still validate `ref_off < cur_off && (cur_off - ref_off) <= 65535`.

    const uint8_t* ip       = src;
    const uint8_t* anchor   = src;
    const uint8_t* iend     = src + src_len;
    const uint8_t* mflimit  = (src_len > kMfLimit) ? (iend - kMfLimit) : src;
    const uint8_t* matchlim = (src_len > kLastLit) ? (iend - kLastLit) : src;

    uint8_t*       op       = dst;
    uint8_t* const oend     = dst + dst_cap;

    if (src_len >= kMfLimit + 1u) {
        hash_table[lz4_hash4(lz4_read32(ip))] = 0;
        ++ip;

        while (ip < mflimit) {
            // Find a match with adaptive step acceleration for incompressible regions (like noisy gradients)
            const uint8_t* match = nullptr;
            uint32_t step_ctr = 1u << 6;
            const uint8_t* next_ip = ip;

            for (;;) {
                ip = next_ip;
                const uint32_t step = step_ctr >> 6;
                ++step_ctr;
                next_ip = ip + step;
                if (next_ip > mflimit) goto emit_last_literals;

                const uint32_t cur_off = static_cast<uint32_t>(ip - src);
                const uint32_t seq     = lz4_read32(ip);
                const uint32_t h       = lz4_hash4(seq);
                const uint32_t ref_off = hash_table[h];
                hash_table[h] = cur_off;

                if (ref_off < cur_off && (cur_off - ref_off) <= 65535u) {
                    const uint8_t* cand = src + ref_off;
                    if (lz4_read32(cand) == seq) {
                        match = cand;
                        break;
                    }
                }
            }

            // Catch up backwards if possible
            while (ip > anchor && match > src && ip[-1] == match[-1]) {
                --ip;
                --match;
            }

            // Emit literals [anchor .. ip)
            const uint32_t lit_len = static_cast<uint32_t>(ip - anchor);
            uint8_t* token         = op++;
            if (op + lit_len + (lit_len >> 8) + 8u >= oend) return 0;

            if (lit_len >= 15u) {
                *token = 0xF0u;
                uint32_t rem = lit_len - 15u;
                while (rem >= 255u) { *op++ = 255u; rem -= 255u; }
                *op++ = static_cast<uint8_t>(rem);
            } else {
                *token = static_cast<uint8_t>(lit_len << 4);
            }

            if (lit_len > 0) {
                std::memcpy(op, anchor, lit_len);
                op += lit_len;
            }

            // Emit match offset + length (and chain consecutive matches!)
            for (;;) {
                const uint16_t offset = static_cast<uint16_t>(ip - match);
                lz4_write16(op, offset);
                op += 2;

                // Extend match forward 8 bytes at a time
                const uint8_t* m_start = ip + kMinMatch;
                ip    += kMinMatch;
                match += kMinMatch;
                while (ip + 8 <= matchlim) {
                    uint64_t a, b;
                    std::memcpy(&a, ip, 8);
                    std::memcpy(&b, match, 8);
                    const uint64_t diff = a ^ b;
                    if (diff != 0) {
                        unsigned long tz = 0;
                        _BitScanForward64(&tz, diff);
                        ip += (tz >> 3);
                        goto match_len_done;
                    }
                    ip    += 8;
                    match += 8;
                }
                while (ip < matchlim && *ip == *match) {
                    ++ip;
                    ++match;
                }
            match_len_done:
                const uint32_t match_len = static_cast<uint32_t>(ip - m_start);
                if (op + (match_len >> 8) + 8u >= oend) return 0;

                if (match_len >= 15u) {
                    *token |= 0x0Fu;
                    uint32_t rem = match_len - 15u;
                    while (rem >= 255u) { *op++ = 255u; rem -= 255u; }
                    *op++ = static_cast<uint8_t>(rem);
                } else {
                    *token |= static_cast<uint8_t>(match_len);
                }

                anchor = ip;
                if (ip >= mflimit) break;

                // Update hash at ip-2 for better ratio
                hash_table[lz4_hash4(lz4_read32(ip - 2))] = static_cast<uint32_t>((ip - 2) - src);

                // Check immediate next match
                const uint32_t cur_off = static_cast<uint32_t>(ip - src);
                const uint32_t seq     = lz4_read32(ip);
                const uint32_t h       = lz4_hash4(seq);
                const uint32_t ref_off = hash_table[h];
                hash_table[h] = cur_off;

                if (ref_off < cur_off && (cur_off - ref_off) <= 65535u && lz4_read32(src + ref_off) == seq) {
                    match = src + ref_off;
                    token = op++;
                    *token = 0;
                    continue;
                }
                ++ip;
                break;
            }
        }
    }

emit_last_literals:
    {
        const uint32_t last_lit = static_cast<uint32_t>(iend - anchor);
        if (op + 1u + last_lit + (last_lit >> 8) + 2u > oend) return 0;
        if (last_lit >= 15u) {
            *op++ = 0xF0u;
            uint32_t rem = last_lit - 15u;
            while (rem >= 255u) { *op++ = 255u; rem -= 255u; }
            *op++ = static_cast<uint8_t>(rem);
        } else {
            *op++ = static_cast<uint8_t>(last_lit << 4);
        }
        if (last_lit > 0) {
            std::memcpy(op, anchor, last_lit);
            op += last_lit;
        }
    }
    return static_cast<uint32_t>(op - dst);
}

// Fast, bounds-checked LZ4 block decompressor.
// Returns decompressed byte count on success, or 0 on malformed stream.
inline uint32_t lz4_decompress_block(
    const uint8_t* __restrict src,
    uint32_t src_len,
    uint8_t* __restrict dst,
    uint32_t dst_cap
) {
    const uint8_t* ip   = src;
    const uint8_t* iend = src + src_len;
    uint8_t*       op   = dst;
    uint8_t* const oend = dst + dst_cap;

    while (ip < iend) {
        const uint8_t token = *ip++;
        uint32_t lit_len = token >> 4;
        if (lit_len == 15u) {
            uint8_t s;
            do {
                if (ip >= iend) return 0;
                s = *ip++;
                lit_len += s;
            } while (s == 255u);
        }
        if (ip + lit_len > iend || op + lit_len > oend) return 0;
        if (lit_len > 0) {
            std::memcpy(op, ip, lit_len);
            ip += lit_len;
            op += lit_len;
        }
        if (ip >= iend) break; // end of block after last literals

        if (ip + 2 > iend) return 0;
        const uint16_t offset = lz4_read16(ip);
        ip += 2;
        if (offset == 0 || offset > static_cast<size_t>(op - dst)) return 0;

        uint32_t match_len = (token & 0x0Fu) + 4u;
        if ((token & 0x0Fu) == 15u) {
            uint8_t s;
            do {
                if (ip >= iend) return 0;
                s = *ip++;
                match_len += s;
            } while (s == 255u);
        }
        if (op + match_len > oend) return 0;

        const uint8_t* match = op - offset;
        if (offset >= 8u && op + match_len + 8u <= oend) {
            uint8_t* const end_m = op + match_len;
            do {
                std::memcpy(op, match, 8);
                op    += 8;
                match += 8;
            } while (op < end_m);
            op = end_m;
        } else if (offset >= match_len) {
            std::memcpy(op, match, match_len);
            op += match_len;
        } else {
            // Overlapping RLE copy (very common on flat cel/transparent regions!)
            if (offset == 1u) {
                std::memset(op, *match, match_len);
                op += match_len;
            } else {
                for (uint32_t k = 0; k < match_len; ++k) {
                    op[k] = match[k];
                }
                op += match_len;
            }
        }
    }
    return static_cast<uint32_t>(op - dst);
}

// High-level framed swap compress/decompress matching CSP's 4-byte length prefix
inline uint32_t swap_lz4_compress_framed(
    const uint8_t* src,
    uint32_t src_len,
    uint8_t* dst,
    uint32_t dst_cap
) {
    if (dst_cap <= kSwapLz4Header) return 0;
    const uint32_t lz4_len = lz4_compress_block(src, src_len, dst + kSwapLz4Header, dst_cap - kSwapLz4Header);
    if (lz4_len == 0) return 0;
    const uint32_t payload_len = 8u + lz4_len;
    std::memcpy(dst + 0, &payload_len, 4);
    std::memcpy(dst + 4, &kSwapLz4Magic, 4);
    std::memcpy(dst + 8, &src_len, 4);
    return kSwapLz4Header + lz4_len;
}

inline bool swap_lz4_is_framed(const uint8_t* src) {
    if (!src) return false;
    uint32_t magic = 0;
    std::memcpy(&magic, src + 4, 4);
    return magic == kSwapLz4Magic;
}

inline bool swap_lz4_decompress_framed(
    const uint8_t* src,
    uint8_t* dst,
    uint32_t dst_cap
) {
    uint32_t payload_len = 0, magic = 0, raw_len = 0;
    std::memcpy(&payload_len, src + 0, 4);
    std::memcpy(&magic, src + 4, 4);
    std::memcpy(&raw_len, src + 8, 4);
    if (magic != kSwapLz4Magic || payload_len < 8u || raw_len > dst_cap) return false;
    const uint32_t lz4_len = payload_len - 8u;
    const uint32_t out_len = lz4_decompress_block(src + kSwapLz4Header, lz4_len, dst, raw_len);
    return out_len == raw_len;
}

} // namespace csp_turbo
