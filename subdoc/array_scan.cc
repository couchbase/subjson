/*
 *     Copyright 2026-Present Couchbase, Inc.
 *
 *   Use of this software is governed by the Business Source License included
 *   in the file licenses/BSL-Couchbase.txt.  As of the Change Date specified
 *   in that file, in accordance with the Business Source License, use of this
 *   software will be governed by the Apache License, Version 2.0, included in
 *   the file licenses/APL2.txt.
 */

/*
 * The array is scanned in blocks of 64 bytes. Each block is classified into
 * bitmasks (one bit per byte) of the characters of interest, the bits for
 * characters inside strings are masked out (by tracking unescaped quotes
 * with a prefix xor), and only the bits for brackets and top-level commas
 * are then visited. This lets us skip over the contents of the array
 * without looking at each character individually.
 */

#include "array_scan.h"
#include "util.h"
#include <array>
#include <bit>
#include <cstdint>
#include <cstring>
#include <limits>

#if defined(__aarch64__) || defined(_M_ARM64)
#include <arm_neon.h>
#define SUBDOC_ARRAY_SCAN_NEON 1
#elif defined(__AVX2__)
#include <immintrin.h>
#define SUBDOC_ARRAY_SCAN_AVX2 1
#elif defined(__SSE2__) || defined(_M_X64)
#include <emmintrin.h>
#define SUBDOC_ARRAY_SCAN_SSE2 1
#endif

/**
 * Force inlining of the helper functions of the scanner
 * (SUBDOC_ALWAYS_INLINE) and of the lambdas in its inner loop
 * (SUBDOC_ALWAYS_INLINE_LAMBDA, placed after the parameter list).
 *
 * classify() and the helpers it uses are called once per 64 byte block,
 * and the lambdas visiting the elements (and the members of objects) are
 * called from several places in scan_container_impl(). The compiler doesn't
 * always inline them at -O2: GCC emits a call to classify() returning the
 * masks through memory (and with AVX2 a vzeroupper on every call), and
 * out-of-line lambdas spill the captured state of the scanner to the stack
 * for every element.
 */
#if defined(_MSC_VER)
#define SUBDOC_ALWAYS_INLINE __forceinline
#define SUBDOC_ALWAYS_INLINE_LAMBDA [[msvc::forceinline]]
#else
#define SUBDOC_ALWAYS_INLINE inline __attribute__((always_inline))
#define SUBDOC_ALWAYS_INLINE_LAMBDA __attribute__((always_inline))
#endif

namespace Subdoc {

namespace {

constexpr size_t BlockSize = 64;

/** Bitmasks for the characters of interest in a 64 byte block */
struct BlockMasks {
    uint64_t quote;
    uint64_t backslash;
    /** '[' and '{' */
    uint64_t open;
    /** ']' and '}' */
    uint64_t close;
    uint64_t comma;
};

/** Bitmasks for quote and backslash characters in a 64 byte block */
struct StringMasks {
    uint64_t quote;
    uint64_t backslash;
};

// The vector helpers used by classify() and classify_string(): a 64 byte
// block is loaded as VectorChunks with load_chunks(), and match_chunks()
// gives the mask of the bytes equal to a character.
#if defined(SUBDOC_ARRAY_SCAN_NEON)
struct VectorChunks {
    uint8x16_t chunk0;
    uint8x16_t chunk1;
    uint8x16_t chunk2;
    uint8x16_t chunk3;
};

SUBDOC_ALWAYS_INLINE VectorChunks load_chunks(const char* block) {
    const auto* ptr = reinterpret_cast<const uint8_t*>(block);
    return {vld1q_u8(ptr),
            vld1q_u8(ptr + 16),
            vld1q_u8(ptr + 32),
            vld1q_u8(ptr + 48)};
}

/** Set bit 0x20 (the case bit of letters) in every byte */
SUBDOC_ALWAYS_INLINE VectorChunks fold_case(const VectorChunks& chunks) {
    const uint8x16_t case_bit = vdupq_n_u8(0x20);
    return {vorrq_u8(chunks.chunk0, case_bit),
            vorrq_u8(chunks.chunk1, case_bit),
            vorrq_u8(chunks.chunk2, case_bit),
            vorrq_u8(chunks.chunk3, case_bit)};
}

/**
 * Build a 64 bit mask from 4 vectors where each lane is either 0xff or 0
 * (NEON lacks an equivalent to SSE's movemask)
 */
SUBDOC_ALWAYS_INLINE uint64_t movemask(uint8x16_t vec0,
                                       uint8x16_t vec1,
                                       uint8x16_t vec2,
                                       uint8x16_t vec3) {
    const uint8x16_t bits = {
            1, 2, 4, 8, 16, 32, 64, 128, 1, 2, 4, 8, 16, 32, 64, 128};
    uint8x16_t sum0 = vpaddq_u8(vandq_u8(vec0, bits), vandq_u8(vec1, bits));
    uint8x16_t sum1 = vpaddq_u8(vandq_u8(vec2, bits), vandq_u8(vec3, bits));
    sum0 = vpaddq_u8(sum0, sum1);
    sum0 = vpaddq_u8(sum0, sum0);
    return vgetq_lane_u64(vreinterpretq_u64_u8(sum0), 0);
}

/** Get the mask of the bytes equal to ch */
SUBDOC_ALWAYS_INLINE uint64_t match_chunks(const VectorChunks& chunks,
                                           char ch) {
    const uint8x16_t needle = vdupq_n_u8(static_cast<uint8_t>(ch));
    return movemask(vceqq_u8(chunks.chunk0, needle),
                    vceqq_u8(chunks.chunk1, needle),
                    vceqq_u8(chunks.chunk2, needle),
                    vceqq_u8(chunks.chunk3, needle));
}
#elif defined(SUBDOC_ARRAY_SCAN_AVX2)
struct VectorChunks {
    __m256i chunk0;
    __m256i chunk1;
};

SUBDOC_ALWAYS_INLINE VectorChunks load_chunks(const char* block) {
    return {_mm256_loadu_si256(reinterpret_cast<const __m256i*>(block)),
            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(block + 32))};
}

/** Set bit 0x20 (the case bit of letters) in every byte */
SUBDOC_ALWAYS_INLINE VectorChunks fold_case(const VectorChunks& chunks) {
    const __m256i case_bit = _mm256_set1_epi8(0x20);
    return {_mm256_or_si256(chunks.chunk0, case_bit),
            _mm256_or_si256(chunks.chunk1, case_bit)};
}

/** Get the mask of the bytes equal to ch */
SUBDOC_ALWAYS_INLINE uint64_t match_chunks(const VectorChunks& chunks,
                                           char ch) {
    const __m256i needle = _mm256_set1_epi8(ch);
    const auto mask0 = static_cast<uint32_t>(
            _mm256_movemask_epi8(_mm256_cmpeq_epi8(chunks.chunk0, needle)));
    const auto mask1 = static_cast<uint32_t>(
            _mm256_movemask_epi8(_mm256_cmpeq_epi8(chunks.chunk1, needle)));
    return uint64_t(mask0) | (uint64_t(mask1) << 32);
}
#elif defined(SUBDOC_ARRAY_SCAN_SSE2)
// Separate members rather than a std::array, as GCC ignores the attributes
// of __m128i used as a template argument (and warns)
struct VectorChunks {
    __m128i chunk0;
    __m128i chunk1;
    __m128i chunk2;
    __m128i chunk3;
};

SUBDOC_ALWAYS_INLINE VectorChunks load_chunks(const char* block) {
    return {_mm_loadu_si128(reinterpret_cast<const __m128i*>(block)),
            _mm_loadu_si128(reinterpret_cast<const __m128i*>(block + 16)),
            _mm_loadu_si128(reinterpret_cast<const __m128i*>(block + 32)),
            _mm_loadu_si128(reinterpret_cast<const __m128i*>(block + 48))};
}

/** Set bit 0x20 (the case bit of letters) in every byte */
SUBDOC_ALWAYS_INLINE VectorChunks fold_case(const VectorChunks& chunks) {
    const __m128i case_bit = _mm_set1_epi8(0x20);
    return {_mm_or_si128(chunks.chunk0, case_bit),
            _mm_or_si128(chunks.chunk1, case_bit),
            _mm_or_si128(chunks.chunk2, case_bit),
            _mm_or_si128(chunks.chunk3, case_bit)};
}

/** Get the mask of the bytes equal to ch */
SUBDOC_ALWAYS_INLINE uint64_t match_chunks(const VectorChunks& chunks,
                                           char ch) {
    const __m128i needle = _mm_set1_epi8(ch);
    auto bits = [needle](__m128i chunk) {
        return uint64_t(static_cast<uint32_t>(
                _mm_movemask_epi8(_mm_cmpeq_epi8(chunk, needle))));
    };
    return bits(chunks.chunk0) | (bits(chunks.chunk1) << 16) |
           (bits(chunks.chunk2) << 32) | (bits(chunks.chunk3) << 48);
}
#endif

#if defined(SUBDOC_ARRAY_SCAN_NEON) || defined(SUBDOC_ARRAY_SCAN_AVX2) || \
        defined(SUBDOC_ARRAY_SCAN_SSE2)
SUBDOC_ALWAYS_INLINE BlockMasks classify(const char* block) {
    const auto chunks = load_chunks(block);
    // '[' (0x5b) and '{' (0x7b) only differ in bit 0x20, and so do
    // ']' (0x5d) and '}' (0x7d): fold the case bit once per vector to
    // match both with one comparison
    const auto folded = fold_case(chunks);
    return {.quote = match_chunks(chunks, '"'),
            .backslash = match_chunks(chunks, '\\'),
            .open = match_chunks(folded, '{'),
            .close = match_chunks(folded, '}'),
            .comma = match_chunks(chunks, ',')};
}

SUBDOC_ALWAYS_INLINE StringMasks classify_string(const char* block) {
    const auto chunks = load_chunks(block);
    return {.quote = match_chunks(chunks, '"'),
            .backslash = match_chunks(chunks, '\\')};
}
#else
SUBDOC_ALWAYS_INLINE BlockMasks classify(const char* block) {
    BlockMasks masks{};
    for (size_t ii = 0; ii < BlockSize; ++ii) {
        const uint64_t bit = uint64_t(1) << ii;
        switch (block[ii]) {
        case '"':
            masks.quote |= bit;
            break;
        case '\\':
            masks.backslash |= bit;
            break;
        case '[':
        case '{':
            masks.open |= bit;
            break;
        case ']':
        case '}':
            masks.close |= bit;
            break;
        case ',':
            masks.comma |= bit;
            break;
        default:
            break;
        }
    }
    return masks;
}

SUBDOC_ALWAYS_INLINE StringMasks classify_string(const char* block) {
    StringMasks masks{};
    for (size_t ii = 0; ii < BlockSize; ++ii) {
        const uint64_t bit = uint64_t(1) << ii;
        if (block[ii] == '"') {
            masks.quote |= bit;
        } else if (block[ii] == '\\') {
            masks.backslash |= bit;
        }
    }
    return masks;
}
#endif

/**
 * Compute the mask of characters which are escaped by a preceding
 * backslash.
 *
 * Uses a branchless O(1) bit-parallel fast path whenever there are no runs
 * of 3 or more consecutive backslashes in the block (which handles any
 * combination of single escapes like `\"` and doubled backslashes `\\` in a
 * few bitwise instructions), falling back to a bit-scanning loop only for
 * runs of 3+ consecutive backslashes. Example of the fast path, with the
 * bits in the order of the characters (bit 0 first):
 *
 *     block       a \ " b \ \ " c
 *     backslash   . 1 . . 1 1 . .
 *     pairs       . . . . 1 . . .    (the first backslash of a pair)
 *     singles     . 1 . . . . . .
 *     escaped     . . 1 . . 1 . .    ((pairs | singles) << 1)
 *
 * The quote following the single backslash and the second backslash of the
 * pair are escaped, and the quote following the pair isn't. A single
 * backslash in the last byte of the block escapes the first byte of the
 * next block (prev_escaped).
 *
 * @param backslash The mask of backslashes in the block
 * @param prev_escaped [in/out] Set if the first character in the block is
 *                     escaped by the last character in the previous block,
 *                     and updated to tell if the first character in the
 *                     next block is escaped.
 * @return The mask of the characters escaped by a backslash (one which
 *         isn't itself escaped)
 */
SUBDOC_ALWAYS_INLINE uint64_t find_escaped(uint64_t backslash,
                                           bool& prev_escaped) {
    uint64_t escaped = 0;
    if (prev_escaped) {
        // The first character is escaped (and if it is a backslash it
        // can't escape the next character)
        escaped = 1;
        backslash &= ~uint64_t(1);
        prev_escaped = false;
    }
    if ((backslash & (backslash << 1) & (backslash << 2)) == 0) [[likely]] {
        // No run of 3+ consecutive backslashes: every contiguous run of
        // backslashes has length 1 (isolated '\') or length 2 ('\\').
        // For each pair '\\', `pairs` has a bit at the first '\', and
        // `singles` has bits at all isolated '\' positions. Both escape the
        // character immediately following them, while the second '\' of a
        // pair is itself escaped and does not escape the character after it.
        const uint64_t pairs = backslash & (backslash >> 1);
        const uint64_t singles = backslash ^ (pairs | (pairs << 1));
        const uint64_t active = pairs | singles;
        prev_escaped = (singles >> (BlockSize - 1)) != 0;
        return escaped | (active << 1);
    }
    while (backslash) {
        const auto idx = std::countr_zero(backslash);
        if (idx == BlockSize - 1) {
            prev_escaped = true;
            break;
        }
        escaped |= uint64_t(1) << (idx + 1);
        // The next character is escaped and can't start an escape sequence
        backslash &= ~(uint64_t(3) << idx);
    }
    return escaped;
}

/**
 * Compute a mask where bit N is set if there is an odd number of bits set
 * in the input from bit 0 to N (inclusive). Applied to the mask of
 * (unescaped) quotes this gives the mask of the characters inside strings.
 *
 * Computed with a 6-step shift-XOR cascade, which stays entirely in
 * general-purpose registers (avoiding GPR-to-NEON round-trip transfers on
 * ARM64).
 *
 * @param bits Bitmask of unescaped quote positions in the 64-byte block
 * @return Bitmask with bit N set for every byte inside a JSON string literal
 */
SUBDOC_ALWAYS_INLINE uint64_t prefix_xor(uint64_t bits) {
    bits ^= bits << 1;
    bits ^= bits << 2;
    bits ^= bits << 4;
    bits ^= bits << 8;
    bits ^= bits << 16;
    bits ^= bits << 32;
    return bits;
}

/**
 * Compare two string views for equality, rejecting strings of length >= 8 that
 * differ in their last 8 bytes before calling `std::memcmp`.
 *
 * Most strings of the same length which aren't equal are then rejected with a
 * single inline 8-byte compare instead of a call to `std::memcmp`, wherever
 * they differ (keys and array elements often share a common prefix, like
 * `"key-number-1"` or `"\"element-number-1\""`, and then only differ in the
 * tail). This makes looking for the last of many such elements or keys
 * 20-35% faster than `operator==`. In return, strings shorter than 8 bytes,
 * equal strings and strings which only differ before their last 8 bytes are
 * compared a fraction of a nanosecond slower. The last 8 bytes are compared
 * again by `std::memcmp`, as leaving them out was measured to be slower.
 *
 * @param lhs First string view
 * @param rhs Second string view
 * @return true if `lhs` and `rhs` have identical length and byte contents
 */
SUBDOC_ALWAYS_INLINE bool fast_equal(std::string_view lhs,
                                     std::string_view rhs) {
    const size_t len = lhs.size();
    if (len != rhs.size()) {
        return false;
    }
    if (len >= 8) {
        uint64_t tail_lhs = 0;
        uint64_t tail_rhs = 0;
        std::memcpy(&tail_lhs, lhs.data() + len - 8, sizeof(uint64_t));
        std::memcpy(&tail_rhs, rhs.data() + len - 8, sizeof(uint64_t));
        if (tail_lhs != tail_rhs) {
            return false;
        }
    }
    return std::memcmp(lhs.data(), rhs.data(), len) == 0;
}

/**
 * Locate the first unescaped quote at or after the block at the given
 * offset. Only the quotes and backslashes are looked at, which makes this
 * faster than processing the blocks in scan_container_impl() when skipping
 * the contents of a (long) string.
 *
 * @param begin The beginning of the buffer
 * @param size The size of the buffer
 * @param offset The offset of the first block to look at
 * @param prev_escaped Set if the first character in that block is escaped
 * @return The offset of the quote, or std::string_view::npos if there is
 *         no unescaped quote in the rest of the buffer
 */
size_t find_unescaped_quote(const char* begin,
                            size_t size,
                            size_t offset,
                            bool prev_escaped) {
    std::array<char, BlockSize> tail;
    for (; offset < size; offset += BlockSize) {
        const char* block = begin + offset;
        if (size - offset < BlockSize) {
            // Pad the last block with whitespace
            tail.fill(' ');
            std::memcpy(tail.data(), block, size - offset);
            block = tail.data();
        }
        const auto masks = classify_string(block);
        uint64_t quotes = masks.quote;
        if (masks.backslash || prev_escaped) {
            quotes &= ~find_escaped(masks.backslash, prev_escaped);
        }
        if (quotes) {
            return offset + std::countr_zero(quotes);
        }
    }
    return std::string_view::npos;
}

/** Placeholder visitor type used when elements aren't visited */
using NoVisitor = bool (*)(std::string_view);

/**
 * When visiting the members of an object, the size of a member value
 * (array or object) beyond which the rest of it is scanned without
 * visiting (rescanning the beginning of it) as that is faster.
 */
constexpr size_t LargeValue = 512;

/** Value for scan_container_impl()'s target when not locating an element */
constexpr size_t NoTarget = std::numeric_limits<size_t>::max();

/**
 * Check if the container whose opening bracket (or brace) is at the given
 * offset is empty
 */
bool is_empty_container(const char* begin, size_t size, size_t pos) {
    size_t idx = pos + 1;
    while (idx < size && is_json_ws(begin[idx])) {
        ++idx;
    }
    return idx < size && (begin[idx] == ']' || begin[idx] == '}');
}

/** Check if the buffer starts with an array (rather than an object) */
bool is_array(std::string_view buffer) {
    return !buffer.empty() && buffer.front() == '[';
}

/** Check if the buffer starts with an object (rather than an array) */
bool is_object(std::string_view buffer) {
    return !buffer.empty() && buffer.front() == '{';
}

/**
 * Scan the array (or object) at the beginning of the buffer.
 *
 * @param buffer The buffer to scan (starting with the opening bracket or
 *               brace)
 * @param visitor If non-null, called with each top-level element (with
 *                surrounding whitespace removed) in order, and the scan
 *                stops with Status::Found when it returns false. When
 *                visiting elements the scan stops with Status::NonPrimitive
 *                if an element is an array or object (once the element has
 *                been scanned). See VisitMembers for objects.
 * @param target If not NoTarget (and visitor is null), the index of the
 *               element to locate; the scan stops with Status::Found once
 *               the element is located.
 * @param max_depth The maximum nesting depth (see scan_array())
 * @tparam VisitMembers Set to scan an object, calling the visitor at the
 *                      beginning of each member (before its value is
 *                      scanned) with the rest of the buffer from the
 *                      member's key. When it returns false the scan stops
 *                      with Status::Found, found_index and element_offset
 *                      referring to the member (element_length is not
 *                      set).
 */
template <typename Visitor, bool VisitMembers = false>
ArrayScanResult scan_container_impl(
        std::string_view buffer,
        Visitor* visitor,
        size_t target = NoTarget,
        size_t max_depth = std::numeric_limits<size_t>::max()) {
    using Status = ArrayScanResult::Status;
    ArrayScanResult result;
    if (buffer.empty() || (buffer.front() != '[' && buffer.front() != '{')) {
        return result;
    }
    if (max_depth == 0) {
        // Not even the container itself fits
        result.status = Status::TooDeep;
        return result;
    }
    const char close = buffer.front() == '[' ? ']' : '}';

    const char* const begin = buffer.data();
    const size_t size = buffer.size();

    // Check for an empty container up front so that we know that every
    // top-level comma separates two elements (or members)
    {
        size_t idx = 1;
        while (idx < size && is_json_ws(begin[idx])) {
            ++idx;
        }
        if (idx == size) {
            return result;
        }
        if (begin[idx] == close) {
            result.status = Status::Success;
            result.length = idx + 1;
            return result;
        }
        if constexpr (VisitMembers) {
            if (!(*visitor)({begin + idx, size - idx}, 0)) {
                result.status = Status::Found;
                result.element_offset = idx;
                return result;
            }
        }
    }

    // The depth includes the container itself (which is the first open
    // bracket we'll find), so top-level commas are at depth 1
    size_t depth = 0;
    size_t num_commas = 0;
    // Offset of the first character of the current top-level element
    // (only maintained when visiting elements)
    size_t element_begin = 1;
    // Set when the current top-level element is an array or object (only
    // when visiting elements)
    bool non_primitive = false;
    // Offset of the last top-level comma seen (0 if none)
    size_t last_comma = 0;
    // Carried over between blocks
    bool prev_escaped = false;
    uint64_t in_string_carry = 0;
    // Offset of the value (array or object) of the current member (only
    // maintained when visiting members)
    size_t value_begin = 0;
    // Set per block when the block contains at least one backslash
    [[maybe_unused]] bool block_has_backslash = false;
    [[maybe_unused]] size_t block_end_offset = 0;

    // Visit the element ending at pos, return false if the scan should
    // stop (with the result updated)
    auto visit = [&](size_t pos) SUBDOC_ALWAYS_INLINE_LAMBDA -> bool {
        if constexpr (VisitMembers) {
            size_t start = pos + 1;
            if (start < size && begin[start] != '"') [[unlikely]] {
                while (start < size && is_json_ws(begin[start])) {
                    ++start;
                }
            }
            const size_t clean_bytes =
                    (!block_has_backslash && start < block_end_offset)
                            ? (block_end_offset - start)
                            : 0;
            if (!(*visitor)({begin + start, size - start}, clean_bytes)) {
                result.status = Status::Found;
                result.found_index = num_commas + 1;
                result.element_offset = start;
                return false;
            }
            return true;
        } else {
            if (non_primitive) {
                result.status = Status::NonPrimitive;
                return false;
            }
            if (!(*visitor)({begin + element_begin, begin + pos})) {
                result.status = Status::Found;
                result.found_index = num_commas;
                return false;
            }
            element_begin = pos + 1;
            return true;
        }
    };

    // The target element ends at pos, return false (the scan should stop)
    auto found_target = [&](size_t pos, bool has_next)
                                SUBDOC_ALWAYS_INLINE_LAMBDA -> bool {
        const auto element = trim_json_ws({begin + element_begin, begin + pos});
        result.status = Status::Found;
        result.element_offset = size_t(element.data() - begin);
        result.element_length = element.size();
        result.has_next = has_next;
        return false;
    };

    // Process the top-level commas in the mask, return false if the
    // scan should stop (with the result updated)
    auto top_level_commas = [&](uint64_t commas, size_t offset)
                                    SUBDOC_ALWAYS_INLINE_LAMBDA -> bool {
        if (visitor == nullptr && target != NoTarget && commas &&
            num_commas + std::popcount(commas) >= target) {
            // The target element begins and/or ends in this range
            while (commas) {
                const size_t pos = offset + std::countr_zero(commas);
                commas &= commas - 1;
                if (num_commas == target) {
                    return found_target(pos, true);
                }
                ++num_commas;
                element_begin = pos + 1;
            }
            return true;
        }
        if (visitor == nullptr) {
            if (commas) {
                num_commas += std::popcount(commas);
                last_comma =
                        offset + (BlockSize - 1) - std::countl_zero(commas);
            }
            return true;
        }
        while (commas) {
            const size_t pos = offset + std::countr_zero(commas);
            commas &= commas - 1;
            if (!visit(pos)) {
                return false;
            }
            ++num_commas;
        }
        return true;
    };

    std::array<char, BlockSize> tail;
    size_t offset = 0;
    while (offset < size) {
        // The offset of the next block to process
        size_t next = offset + BlockSize;
        const char* block = begin + offset;
        if (size - offset < BlockSize) {
            // Pad the last block with whitespace
            tail.fill(' ');
            std::memcpy(tail.data(), block, size - offset);
            block = tail.data();
        }

        const auto masks = classify(block);
        if constexpr (VisitMembers) {
            block_has_backslash = (masks.backslash != 0);
            block_end_offset = next;
        }
        uint64_t quotes = masks.quote;
        if (masks.backslash || prev_escaped) {
            quotes &= ~find_escaped(masks.backslash, prev_escaped);
        }
        if (quotes == 0 && in_string_carry) {
            // The whole block is inside a (long) string; continue at the
            // quote ending it (which isn't escaped)
            offset = find_unescaped_quote(begin, size, next, prev_escaped);
            if (offset == std::string_view::npos) {
                break;
            }
            prev_escaped = false;
            continue;
        }
        const uint64_t in_string = prefix_xor(quotes) ^ in_string_carry;
        in_string_carry = uint64_t(int64_t(in_string) >> 63);

        uint64_t brackets = (masks.open | masks.close) & ~in_string;
        uint64_t unread_commas = masks.comma & ~in_string;

        // Commas are only interesting at the top level (depth == 1).
        // When depth >= 2 (inside a nested container), scan through nested
        // brackets in a tight inner loop until returning to depth 1, then
        // mask out all nested commas before the closing bracket at once.
        while (brackets) {
            if (depth >= 2) {
                while (brackets) {
                    const uint64_t inner_bracket = brackets & (~brackets + 1);
                    brackets &= brackets - 1;
                    if (masks.open & inner_bracket) {
                        ++depth;
                        if (depth == max_depth) [[unlikely]] {
                            const size_t inner_idx =
                                    std::countr_zero(inner_bracket);
                            if (!is_empty_container(
                                        begin, size, offset + inner_idx)) {
                                result.status = Status::TooDeep;
                                return result;
                            }
                        }
                    } else if (--depth == 1) {
                        unread_commas &= ~(inner_bracket - 1);
                        break;
                    }
                }
                continue;
            }

            // The lowest remaining bracket, and its index in the block
            const uint64_t bracket = brackets & (~brackets + 1);
            const size_t idx = std::countr_zero(brackets);
            brackets &= brackets - 1;
            if (depth == 1) {
                const uint64_t top_commas = unread_commas & (bracket - 1);
                if (top_commas && !top_level_commas(top_commas, offset)) {
                    return result;
                }
                unread_commas &= ~top_commas;
            }

            if (masks.open & bracket) {
                if constexpr (VisitMembers) {
                    if (depth == 1) {
                        // The value of a member
                        value_begin = offset + idx;
                    }
                } else if (depth == 1 && visitor != nullptr) {
                    // Elements can't be compared with non-primitives. This
                    // is reported when the element is visited (once it has
                    // been scanned), so that a depth error in it takes
                    // precedence.
                    non_primitive = true;
                }
                ++depth;
                if (depth == max_depth) [[unlikely]] {
                    // A container at the maximum depth must be empty
                    if (!is_empty_container(begin, size, offset + idx)) {
                        result.status = Status::TooDeep;
                        return result;
                    }
                }
                continue;
            }

            if (depth == 0) {
                // Close before the array started?
                return result;
            }
            if (--depth == 0) {
                const size_t pos = offset + idx;
                if (begin[pos] != close) {
                    return result;
                }
                if constexpr (!VisitMembers) {
                    if (visitor != nullptr && !visit(pos)) {
                        return result;
                    }
                }
                if (target != NoTarget && num_commas == target) {
                    found_target(pos, false);
                    return result;
                }
                result.status = Status::Success;
                result.length = pos + 1;
                result.num_elements = num_commas + 1;
                if (target == NoTarget) {
                    const auto last = trim_json_ws(
                            {begin + (last_comma ? last_comma + 1 : 1),
                             begin + pos});
                    result.element_offset = size_t(last.data() - begin);
                    result.element_length = last.size();
                }
                return result;
            }
        }
        if (depth == 1 && unread_commas &&
            !top_level_commas(unread_commas, offset)) {
            return result;
        }
        if constexpr (VisitMembers) {
            if (depth > 1 && next - value_begin > LargeValue) {
                // The value of the current member is large; the rest of
                // it is scanned faster without visiting anything
                const auto value = scan_container_impl<NoVisitor>(
                        {begin + value_begin, size - value_begin},
                        nullptr,
                        NoTarget,
                        max_depth - 1);
                if (value.status != Status::Success) {
                    result.status = value.status;
                    return result;
                }
                next = value_begin + value.length;
                depth = 1;
                in_string_carry = 0;
                prev_escaped = false;
            }
        }
        offset = next;
    }

    // Ran off the end of the buffer
    return result;
}

} // namespace

ArrayScanResult scan_array(std::string_view buffer,
                           std::string_view needle,
                           size_t max_depth) {
    if (!is_array(buffer)) {
        return {};
    }
    if (needle.empty()) {
        return scan_container_impl<NoVisitor>(
                buffer, nullptr, NoTarget, max_depth);
    }
    // Check element lengths before trimming whitespace:
    // - A `needle` with leading or trailing whitespace can never equal a
    //   whitespace-trimmed element, so we only need to validate the array and
    //   check that all elements are primitives.
    // - Trimming whitespace can only shrink `raw`, so `raw.size() <
    //   needle.size()` can never match `needle` and requires zero memory loads
    //   of the element.
    // - When `raw.size() == needle.size()`, `trim_json_ws(raw) == needle` iff
    //   `raw == needle`.
    // - When `raw.size() > needle.size()`, `trim_json_ws(raw)` can only match
    //   `needle` if `raw` actually has leading or trailing whitespace.
    const bool needle_has_ws =
            is_json_ws(needle.front()) || is_json_ws(needle.back());
    auto compare = [needle, needle_has_ws](
                           std::string_view raw) SUBDOC_ALWAYS_INLINE_LAMBDA {
        if (needle_has_ws || raw.size() < needle.size()) {
            return true;
        }
        if (raw.size() == needle.size()) {
            return !fast_equal(raw, needle);
        }
        if (static_cast<uint8_t>(raw.front()) <= 0x20 ||
            static_cast<uint8_t>(raw.back()) <= 0x20) [[unlikely]] {
            return !fast_equal(trim_json_ws(raw), needle);
        }
        return true;
    };
    return scan_container_impl(buffer, &compare, NoTarget, max_depth);
}

ArrayScanResult find_array_element(std::string_view buffer,
                                   size_t index,
                                   size_t max_depth) {
    if (!is_array(buffer)) {
        return {};
    }
    return scan_container_impl<NoVisitor>(buffer, nullptr, index, max_depth);
}

ArrayScanResult scan_container(std::string_view buffer, size_t max_depth) {
    return scan_container_impl<NoVisitor>(buffer, nullptr, NoTarget, max_depth);
}

ArrayScanResult find_object_member(std::string_view buffer,
                                   std::string_view key,
                                   size_t max_depth) {
    if (!is_object(buffer)) {
        return {};
    }
    bool escaped = false;
    // A raw key without a backslash is equal to its unescaped key, so it
    // can't be equal to a (decoded) requested key with a quote or a
    // backslash
    const bool key_has_quote = key.find('"') != std::string_view::npos;
    const bool key_has_backslash = key.find('\\') != std::string_view::npos;
    // Return false (to stop the scan) if the member (beginning with its
    // key) has the requested key or a key with an escape sequence which
    // may be equal to it. Keys with an escape are left to the caller to
    // decode and compare (Status::Escaped). Examples for the key ab (raw key
    // in the document -> result):
    //
    //     ab          found
    //     xb          skipped (the first character differs)
    //     ac, abc     skipped
    //     \u0061b     escaped (starts with an escape)
    //     a\u0062     escaped (an escape within the length of the key)
    //     ab\n        escaped (continues with an escape)
    //
    // and for the key a":" (raw key a, followed by the colon and value):
    //
    //     a":""}      skipped (the raw key ends at the quote)
    auto visitor = [key, key_has_quote, key_has_backslash, &escaped](
                           std::string_view member,
                           size_t clean_bytes) SUBDOC_ALWAYS_INLINE_LAMBDA {
        if (member.size() <= key.size() + 1 || member.front() != '"') {
            return true;
        }
        const char* const raw = member.data() + 1;
        if (!key.empty() && raw[0] != key[0] && raw[0] != '\\') {
            // Most keys differ in the first character
            return true;
        }
        // Fast path when the current 64-byte block has no backslashes and the
        // entire key candidate (including its closing quote) lies within that
        // block: the key cannot contain an escape sequence, so it matches iff
        // its closing quote is at raw[key.size()] and the key bytes are equal
        // (and the requested key has no quote, which the raw key would have
        // to escape).
        if (clean_bytes >= key.size() + 2) {
            return key_has_quote || !(raw[key.size()] == '"' &&
                                      fast_equal({raw, key.size()}, key));
        }
        // The unescaped key is equal to the raw key up to the first
        // backslash, so it can only be equal to the requested key if the
        // raw key is, or if there is a backslash where they differ (or
        // before; it is cheaper to look for one in the whole prefix)
        if (fast_equal({raw, key.size()}, key)) {
            // A backslash in the prefix may also be part of the requested
            // key, so a byte-wise match isn't conclusive: leave the
            // comparison to the caller
            if (!key_has_backslash) {
                if (key_has_quote) {
                    // The (decoded) requested key contains a quote, but in
                    // the raw key it isn't escaped and ends the key, so the
                    // raw key is shorter
                    return true;
                }
                if (raw[key.size()] == '"') {
                    return false;
                }
                if (raw[key.size()] != '\\') {
                    return true;
                }
            }
        } else {
            // clean_bytes counts from the opening quote, so the first
            // clean_bytes - 1 bytes of the raw key are known to have no
            // backslash: only look for one in the rest of the prefix
            const size_t skip =
                    std::min(clean_bytes > 1 ? clean_bytes - 1 : 0, key.size());
            if (std::memchr(raw + skip, '\\', key.size() - skip) == nullptr) {
                return true;
            }
        }
        escaped = true;
        return false;
    };
    auto result = scan_container_impl<decltype(visitor), true>(
            buffer, &visitor, NoTarget, max_depth);
    if (escaped) {
        result.status = ArrayScanResult::Status::Escaped;
    }
    return result;
}

size_t find_string_end(std::string_view buffer) {
    if (buffer.empty() || buffer.front() != '"') {
        return std::string_view::npos;
    }
    const auto quote = find_unescaped_quote(
            buffer.data() + 1, buffer.size() - 1, 0, false);
    // The offset from the opening quote
    return quote == std::string_view::npos ? quote : quote + 1;
}

ArrayScanResult filter_array(std::string_view buffer,
                             std::string_view needle,
                             bool remove_all,
                             std::string& survivors,
                             size_t max_depth) {
    // Survivors are copied in runs of consecutive elements (including the
    // separators between them) rather than one by one
    const char* run_begin = nullptr;
    const char* run_end = nullptr;
    size_t num_removed = 0;
    auto flush = [&]() SUBDOC_ALWAYS_INLINE_LAMBDA {
        if (run_begin != nullptr) {
            if (!survivors.empty()) {
                survivors.push_back(',');
            }
            survivors.append(run_begin, run_end);
            run_begin = nullptr;
        }
    };
    auto filter = [&](std::string_view raw) SUBDOC_ALWAYS_INLINE_LAMBDA {
        const auto element = trim_json_ws(raw);
        if ((remove_all || num_removed == 0) && fast_equal(element, needle)) {
            ++num_removed;
            flush();
        } else {
            if (run_begin == nullptr) {
                run_begin = element.data();
            }
            run_end = element.data() + element.size();
        }
        return true;
    };
    if (!is_array(buffer)) {
        return {};
    }
    auto result = scan_container_impl(buffer, &filter, NoTarget, max_depth);
    if (result.status == ArrayScanResult::Status::Success) {
        flush();
        result.num_removed = num_removed;
    }
    return result;
}

} // namespace Subdoc
