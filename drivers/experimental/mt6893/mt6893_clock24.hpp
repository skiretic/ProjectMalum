// SPDX-License-Identifier: MIT
#pragma once
/* Apple's audio libraries are built for a 24 MHz timer, as in all of Apple's machines: they turn ticks into seconds with
 * the doubles 24000000.0 and 1 / 24000000.0 and never ask how fast the timer is. mt6893_clock24.cpp gives those
 * constants the machine's own frequency when their pages are read. Swift's Task.sleep and Clock.sleep have the same
 * number in their code: they turn a deadline into ticks as nanoseconds * 3 / 125. With a slower timer each such sleep ends far
 * too late, with a faster one at once. The audio code has the ratio in its instructions as well, among others where
 * CoreAudio's thread waits for its next buffer: mt6893_clock24_code.hpp lists them. This part has nothing of the kernel in it:
 * tests/mt6893_clock24_test.cpp runs it. */

#include <stddef.h>
#include <stdint.h>

#include "mt6893_clock24_code.hpp"

namespace malum::mt6893_clock24 {

inline constexpr uint32_t kAppleHz = 24000000u;
inline constexpr uint32_t kPageBytes = 0x4000u;
inline constexpr uint16_t kNone = 0xFFFFu;

/* A page of the shared cache's text files: its place in the file, page_hash() of the 16 KiB as Apple ships them, and
 * where in it the constants are. The hash ties an entry to one build of macOS. find_clock_constants.py writes these. */
struct page {
    uint32_t file_offset;
    uint64_t hash;
    uint16_t frequency, reciprocal;
};

/* macOS 27.3.1 (26C91), dyld_shared_cache_arm64e. Every use of these constants converts between ticks and seconds. */
inline constexpr page kPages[] = {
    {0x48B0000u, 0xCE46D5B5C5A75C84ull, 0x06A0u, 0x0698u}, /* AVFAudio */
    {0x74CC000u, 0x25F0F673E1749815ull, 0x3E38u, kNone},   /* AudioDSPGraph */
    {0x6014000u, 0xDA257EF0EDF3F7ECull, 0x1940u, 0x19C0u}, /* AudioToolbox */
    {0x6B78000u, 0xD3B13745BAF66D99ull, 0x1C00u, 0x2070u}, /* AudioToolboxCore */
    {0x4560000u, 0x5D312238D89252D9ull, 0x0510u, 0x0558u}, /* CoreAudio */
    {0x7690000u, 0x04CA323B4E39DAF1ull, kNone, 0x0460u},   /* CoreHaptics */
    {0x4744000u, 0x942DE77578F7C830ull, 0x2758u, 0x2700u}, /* PHASE */
    {0x1CDC000u, 0xBD40F61FE3B1D041ull, 0x0D60u, 0x0BC8u}, /* VoiceProcessor */
    {0x7B60000u, 0xF55A6E1C7953713Aull, 0x0C58u, kNone},   /* caulk */
};

/* swift_dispatchEnqueueWithDeadline in libswift_Concurrency: x8 has the deadline in nanoseconds, below 2^63, and x21 gets
 * the ticks. Up to 2^64 / 3 it goes to `sum`, ten instructions that multiply first; above, it divides first. */
struct sleep_code {
    uint32_t file_offset;
    uint64_t hash;
    uint16_t branch, sum;
};

inline constexpr sleep_code kSwiftSleep = {0x42AC000u, 0x2DD419AF0C0C7C48ull, 0x2C48u, 0x2D1Cu};

inline constexpr uint32_t kSumWords = 9u; /* the tenth goes back */

/* ceil(2^64 * hz / 10^9), for hz below 10^9: nanoseconds * this / 2^64 are the ticks, at most one too many, never too few. */
inline constexpr uint64_t ticks_factor(uint32_t hz) noexcept {
    uint64_t factor = 0u, rest = hz;
    for (uint32_t i = 0u; i < 2u; ++i) {
        const uint64_t part = rest << 32;
        factor = (factor << 32) + part / 1000000000u;
        rest = part % 1000000000u;
    }
    return factor + (rest != 0u);
}

inline constexpr void sleep_sum(uint32_t (&out)[kSumWords], uint32_t hz) noexcept {
    const uint64_t factor = ticks_factor(hz);
    for (uint32_t i = 0u; i < 4u; ++i) /* movz, movk x9, #part, lsl #16 * i */
        out[i] = (i == 0u ? 0xD2800009u : 0xF2800009u) | i << 21 |
                 static_cast<uint32_t>(factor >> (16u * i) & 0xFFFFu) << 5;
    out[4] = 0x9BC97D15u; /* umulh x21, x8, x9 */
    for (uint32_t i = 5u; i < kSumWords; ++i)
        out[i] = 0xD503201Fu; /* nop */
}

inline constexpr uint64_t page_hash(const uint64_t *words) noexcept {
    uint64_t h = 0u;
    for (uint32_t i = 0u; i < kPageBytes / 8u; ++i) {
        h = (h ^ words[i]) * 0x9E3779B97F4A7C15ull;
        h ^= h >> 32;
    }
    return h;
}

/* Bits of the double hz; the kext has no floating point. */
inline constexpr uint64_t frequency_bits(uint32_t hz) noexcept {
    if (hz == 0u) return 0u;
    const uint32_t zeros = static_cast<uint32_t>(__builtin_clz(hz));
    const uint64_t mantissa = static_cast<uint64_t>(hz) << (21u + zeros); /* the leading 1 in bit 52 */
    return (static_cast<uint64_t>(1023u + 31u - zeros) << 52) | (mantissa & ((1ull << 52) - 1u));
}

/* Bits of the double nearest to 1.0 / hz, for hz above 1. */
inline constexpr uint64_t reciprocal_bits(uint32_t hz) noexcept {
    if (hz < 2u) return 0u;
    if ((hz & (hz - 1u)) == 0u) return (1023ull - static_cast<uint32_t>(__builtin_ctz(hz))) << 52;
    /* 2^(width - 1) < hz < 2^width, so 2^(52 + width) / hz has its leading 1 in bit 52. In steps of 32 bits at most,
     * without a division of 128 bits, which the kext has no library for. */
    const uint32_t width = 32u - static_cast<uint32_t>(__builtin_clz(hz));
    uint64_t quotient = 0u, rest = 1u;
    for (uint32_t left = 52u + width; left != 0u;) {
        const uint32_t step = left < 32u ? left : 32u;
        const uint64_t part = rest << step; /* rest < 2^32 */
        quotient = (quotient << step) + part / hz;
        rest = part % hz;
        left -= step;
    }
    if (rest * 2u >= hz) ++quotient; /* never a tie: hz is not a power of two */
    return ((1023ull - width) << 52) + (quotient - (1ull << 52));
}

enum class result : uint8_t {
    other,   /* not one of the pages */
    foreign, /* the place is right, the content is not: another build, or changed before */
    changed,
    changed_code, /* the caller makes the instruction caches see it */
};

inline constexpr const page *find(uint64_t file_offset) noexcept {
    for (const page &p : kPages)
        if (p.file_offset == file_offset) return &p;
    return nullptr;
}

/* What an entry of kCodeWords is. Nanoseconds = ticks * 125 / 3 at 24 MHz, ticks * numerator / denominator here. */
enum class code_change : uint8_t {
    numerator,   /* mov wN, #125 */
    denominator, /* mov wN, #3 */
    hz_low,      /* mov wN, #0x3600 */
    hz_high,     /* movk wN, #0x16e, lsl #16 */
    triple_x8,   /* add x0, xN, xN, lsl #1: becomes mul x0, xN, x8, which has the denominator */
    triple_x9,   /* the same with x9 */
    /* The least and the most computing time of a real-time thread, 50 us and 50 ms. */
    least_mov,  /* mov wN, #1200 */
    least_cmp,  /* cmp wN, #1200 */
    most_low,   /* mov wN, #0x4f80 */
    most_high,  /* movk wN, #0x12, lsl #16 */
    tenth_low,  /* a tenth of a second: mov wN, #0x9f00 */
    tenth_high, /* movk wN, #0x24, lsl #16 */
};

struct ratio {
    uint32_t hz, numerator, denominator;
};

inline constexpr ratio ratio_of(uint32_t hz) noexcept {
    uint32_t a = 1000000000u, b = hz;
    while (b != 0u) {
        const uint32_t rest = a % b;
        a = b;
        b = rest;
    }
    return {hz, 1000000000u / a, hz / a};
}

/* The instruction for this machine's timer, 0 if `old` is not what Apple's page has there. */
inline constexpr uint32_t new_code(uint32_t old, code_change what, const ratio &r) noexcept {
    const auto number = [&](uint32_t instruction, uint32_t apples, uint32_t ours) -> uint32_t {
        const uint32_t base = instruction | (old & 31u);
        return old == (base | apples << 5) ? base | ours << 5 : 0u;
    };
    switch (what) {
    case code_change::numerator:
        return number(0x52800000u, 125u, r.numerator);
    case code_change::denominator:
        return number(0x52800000u, 3u, r.denominator);
    case code_change::hz_low:
        return number(0x52800000u, kAppleHz & 0xFFFFu, r.hz & 0xFFFFu);
    case code_change::hz_high:
        return number(0x72A00000u, kAppleHz >> 16, r.hz >> 16);
    case code_change::least_mov:
        return number(0x52800000u, kAppleHz / 20000u, r.hz / 20000u);
    case code_change::least_cmp: {
        const uint32_t base = 0x7100001Fu | (old & 31u << 5), least = r.hz / 20000u;
        return old == (base | kAppleHz / 20000u << 10) && least < 4096u ? base | least << 10 : 0u;
    }
    case code_change::most_low:
        return number(0x52800000u, kAppleHz / 20u & 0xFFFFu, r.hz / 20u & 0xFFFFu);
    case code_change::most_high:
        return number(0x72A00000u, kAppleHz / 20u >> 16, r.hz / 20u >> 16);
    case code_change::tenth_low:
        return number(0x52800000u, kAppleHz / 10u & 0xFFFFu, r.hz / 10u & 0xFFFFu);
    case code_change::tenth_high:
        return number(0x72A00000u, kAppleHz / 10u >> 16, r.hz / 10u >> 16);
    case code_change::triple_x8:
    case code_change::triple_x9: {
        const uint32_t n = old >> 5 & 31u, factor = what == code_change::triple_x8 ? 8u : 9u;
        return old == (0x8B000400u | n << 16 | n << 5) ? 0x9B007C00u | factor << 16 | n << 5 : 0u;
    }
    }
    return 0u;
}

/* Two files can have a page of the table at the same offset, so every entry for it gets its turn. */
template <class Writable>
inline result correct_code(uint64_t *words, uint64_t file_offset, uint32_t hz, Writable writable) noexcept {
    const ratio r = ratio_of(hz);
    if (r.numerator > 0xFFFFu || r.denominator > 0xFFFFu)
        return result::other; /* does not fit into the instructions */
    auto *code = reinterpret_cast<uint32_t *>(words);
    result found = result::other;
    for (const code_page &p : kCodePages) {
        if (p.file_offset != file_offset) continue;
        found = result::foreign;
        const auto replacement = [&](uint32_t i) {
            const uint16_t entry = kCodeWords[p.first + i];
            return new_code(code[entry & 0xFFFu], static_cast<code_change>(entry >> 12), r);
        };
        bool same = true;
        for (uint32_t i = 0u; same && i < p.count; ++i)
            same = replacement(i) != 0u;
        if (!same || page_hash(words) != p.hash || !writable(words)) continue;
        for (uint32_t i = 0u; i < p.count; ++i)
            code[kCodeWords[p.first + i] & 0xFFFu] = replacement(i);
        return result::changed_code;
    }
    return found;
}

/* `words` is the page at file_offset, as it was read. Several files of the cache have a page there; the hash says if it is
 * the right one. `writable(words)` is asked before the first store. */
template <class Writable>
inline result correct(uint64_t *words, uint64_t file_offset, uint32_t hz, Writable writable) noexcept {
    const page *p = find(file_offset);
    if (hz < 2u || hz == kAppleHz) return result::other;
    if (file_offset == kSwiftSleep.file_offset) {
        if (hz >= 1000000000u || page_hash(words) != kSwiftSleep.hash || !writable(words))
            return result::foreign;
        auto *code = reinterpret_cast<uint32_t *>(words);
        uint32_t sum[kSumWords] = {};
        sleep_sum(sum, hz);
        for (uint32_t i = 0u; i < kSumWords; ++i)
            code[kSwiftSleep.sum / 4u + i] = sum[i];
        code[kSwiftSleep.branch / 4u] =
            0x14000000u | (kSwiftSleep.sum - kSwiftSleep.branch) / 4u; /* b, always */
        return result::changed_code;
    }
    if (!p) return correct_code(words, file_offset, hz, writable);
    if (p->frequency != kNone && words[p->frequency / 8u] != frequency_bits(kAppleHz)) return result::foreign;
    if (p->reciprocal != kNone && words[p->reciprocal / 8u] != reciprocal_bits(kAppleHz))
        return result::foreign;
    if (page_hash(words) != p->hash || !writable(words)) return result::foreign;
    if (p->frequency != kNone) words[p->frequency / 8u] = frequency_bits(hz);
    if (p->reciprocal != kNone) words[p->reciprocal / 8u] = reciprocal_bits(hz);
    return result::changed;
}

} // namespace malum::mt6893_clock24
