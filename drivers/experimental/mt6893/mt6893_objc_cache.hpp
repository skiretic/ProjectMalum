// SPDX-License-Identifier: MIT
#pragma once
/* objc_msgSend on cores without FEAT_LSE2. The runtime writes an entry of a class's method cache, {function, selector},
 * with one STP and objc_msgSend reads it with one LDP. Every Apple chip does both in one piece; the Cortex-A55 and A78 do not
 * promise it. A reader that gets the new selector with the old function, 0, jumps to address 0.
 *
 * An entry goes from {0, 0} to its value once and stays, so 0 is the only wrong function there can be. With it the lookup has
 * to go on as if the entry was not there yet: the slow path takes the runtime's lock and finds the method. That takes one
 * instruction, CBZ, in place of an EOR whose result only pointer authentication uses, which these cores do not have
 * either. mt6893_clock24.cpp changes the page in memory, right after the kernel's check of it.
 *
 * libobjc has the code in a small library of its own, 36 times in the shared cache, each time in the page of its Mach-O
 * header. This part has nothing of the kernel in it: tests/mt6893_objc_cache_test.cpp runs it. */

#include <stdint.h>

namespace malum::mt6893_objc_cache {

inline constexpr uint32_t kPageWords = 4096u;
/* objc_msgSend, objc_msgSendSuper2 and the two lookups that return the function. The fifth reader, cache_getImp, treats 0
 * as a miss by itself. */
inline constexpr uint32_t kSites = 4u;

/* After the first load of a lookup:
 *   ldp x17, x9, [x13], #-16; cmp x9, x1; b.ne next; eor x10, x10, x1; eor x10, x10, x16; brab x17, x10 or autib x17, x10
 *   next: cbz x9, miss
 *   miss: pacibsp
 * The second loop of a lookup jumps to the same first eor. */
struct site {
    uint32_t at;   /* the first eor */
    uint32_t miss; /* both in instructions from the start of the page */
};

inline constexpr uint32_t branch_target(uint32_t from, uint32_t word) noexcept { /* B.cond and CBZ */
    const auto offset = static_cast<int32_t>(word << 8) >> 13;
    return from + static_cast<uint32_t>(offset);
}

inline constexpr bool find_site(const uint32_t *code, uint32_t load, site &out) noexcept {
    if (load + 6u > kPageWords || code[load] != 0xA8FF25B1u || code[load + 1u] != 0xEB01013Fu ||
        (code[load + 2u] & 0xFF00001Fu) != 0x54000001u || code[load + 3u] != 0xCA01014Au ||
        code[load + 4u] != 0xCA10014Au || (code[load + 5u] != 0xD71F0E2Au && code[load + 5u] != 0xDAC11551u))
        return false;
    const uint32_t next = branch_target(load + 2u, code[load + 2u]);
    if (next >= kPageWords || (code[next] & 0xFF00001Fu) != 0xB4000009u) return false;
    out = {load + 3u, branch_target(next, code[next])};
    return out.miss < kPageWords && code[out.miss] == 0xD503237Fu;
}

inline constexpr uint32_t cbz_x17(const site &s) noexcept {
    return 0xB4000011u | ((s.miss - s.at) & 0x7FFFFu) << 5;
}

enum class result : uint8_t {
    other,   /* no message-send library */
    unknown, /* has the loads, but not the code above: another version of it */
    changed, /* the caller makes the instruction caches see it */
};

/* `writable(code)` is asked before the first store. Changes all sites or none. */
template <class Writable> inline result correct(uint32_t *code, Writable writable) noexcept {
    if (code[0] != 0xFEEDFACFu || code[1] != 0x0100000Cu)
        return result::other; /* a 64-bit Arm Mach-O header */
    site sites[kSites] = {};
    uint32_t count = 0u, loads = 0u;
    for (uint32_t i = 0u; i < kPageWords; ++i) {
        if (code[i] != 0xA8FF25B1u) continue;
        ++loads;
        site s = {};
        if (!find_site(code, i, s)) continue;
        if (count < kSites) sites[count] = s;
        ++count;
    }
    if (loads == 0u) return result::other;
    if (count != kSites || !writable(code)) return result::unknown;
    for (const site &s : sites)
        code[s.at] = cbz_x17(s);
    return result::changed;
}

/* ID_AA64ISAR1_EL1 and ID_AA64MMFR2_EL1. With pointer authentication the EOR is needed; with FEAT_LSE2 nothing is torn. */
inline constexpr bool needed(uint64_t isar1, uint64_t isar2, uint64_t mmfr2) noexcept {
    const bool authentication =
        (isar1 & 0xFF000FF0ull) != 0u || (isar2 & 0xFF00ull) != 0u; /* API, APA, GPA, GPI; APA3, GPA3 */
    const bool lse2 = (mmfr2 >> 32 & 0xFu) != 0u;
    return !authentication && !lse2;
}

} // namespace malum::mt6893_objc_cache
