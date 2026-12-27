#pragma once
/* Apple's audio libraries are built for a 24 MHz timer, as in all of Apple's machines: they turn ticks into seconds with
 * the doubles 24000000.0 and 1 / 24000000.0 and never ask how fast the timer is. mt6893_clock24.cpp gives those
 * constants the machine's own frequency when their pages are read. This part has nothing of the kernel in it:
 * tests/mt6893_clock24_test.cpp runs it. */

#include <stddef.h>
#include <stdint.h>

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
};

inline constexpr const page *find(uint64_t file_offset) noexcept {
    for (const page &p : kPages)
        if (p.file_offset == file_offset) return &p;
    return nullptr;
}

/* `words` is the page at file_offset, as it was read. Several files of the cache have a page there; the hash says if it is
 * the right one. `writable(words)` is asked before the first store. */
template <class Writable>
inline result correct(uint64_t *words, uint64_t file_offset, uint32_t hz, Writable writable) noexcept {
    const page *p = find(file_offset);
    if (!p || hz < 2u || hz == kAppleHz) return result::other;
    if (p->frequency != kNone && words[p->frequency / 8u] != frequency_bits(kAppleHz)) return result::foreign;
    if (p->reciprocal != kNone && words[p->reciprocal / 8u] != reciprocal_bits(kAppleHz))
        return result::foreign;
    if (page_hash(words) != p->hash || !writable(words)) return result::foreign;
    if (p->frequency != kNone) words[p->frequency / 8u] = frequency_bits(hz);
    if (p->reciprocal != kNone) words[p->reciprocal / 8u] = reciprocal_bits(hz);
    return result::changed;
}

} // namespace malum::mt6893_clock24
