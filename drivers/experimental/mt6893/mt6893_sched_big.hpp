// SPDX-License-Identifier: MIT
#pragma once
/* Which cores the kernel's scheduler tries first (mt6893_sched_big.cpp). The code in the kernel is boards/experimental/retroid-pocket-4-pro/boot/sched_big.c;
 * here is only when it applies. */

#include <stdint.h>

namespace malum::mt6893_sched_big {

/* el1_only.py: its SCHED_WORD_VA, SCHED_MOVES_VA, SCHED_MARK_VA and SCHED_MARK. */
inline constexpr uint64_t kWordAt = 0xFFFFFE000AD91FE0ull, kMovesAt = kWordAt + 8u, kMarkAt = kWordAt + 16u,
                          kMark = 0x6769426465686353ull;

inline constexpr uint64_t kMissedAt = kWordAt - 64u, kPullsAt = kMissedAt + 8u; /* counts */
inline constexpr uint64_t kPull = 1ull << 32;                                   /* sched_big.h's flag */

inline constexpr uint32_t kFront = 46u, kNormal = 31u,
                          kNobody = 0xFFFFu; /* the least priority that belongs on a big core */
/* From the throttle point on, where the clocks go down too (mt6893_clock_policy.hpp), new work stays off the big cores while a
 * small one is idle. Some degrees lower they get it again. */
inline constexpr int32_t kOffMc = 80000, kOnMc = 75000;

/* sched_big.h's word. */
inline constexpr uint64_t word(uint32_t cores, uint32_t first_big, uint32_t floor) noexcept {
    const uint32_t all = cores >= 8u ? 0xFFu : (1u << cores) - 1u;
    const uint32_t small_cores = first_big >= 8u ? all : all & ((1u << first_big) - 1u);
    const uint32_t big = all & ~small_cores;
    return big == 0u || small_cores == 0u ? 0u
                                          : big | small_cores << 8u | static_cast<uint64_t>(floor) << 16u;
}
inline constexpr bool hot(bool was, int32_t mc) noexcept {
    return was ? mc >= kOnMc : mc >= kOffMc;
}

/* malum_sched_big: 0 as Apple's kernel does it, 1 for what the user looks at or hears, 2 for ordinary work too. 3 and 4: as 1 and 2,
 * and a big core that becomes idle also fetches such work from a small one. */
void start() noexcept;
/* From the thread that watches the temperatures. Neither locks nor waits. */
void heat(int32_t chip_mc) noexcept;
/* Threads taken from a small core to an idle big one, and how often heat took the big ones away. False: not in use. */
struct Counts {
    uint64_t moves;  /* off a small core because a big one was idle */
    uint64_t missed; /* a small core took one from the queue while a big one was idle or on its way */
    uint64_t pulls;  /* times that a big core asked for one */
};
bool counts(Counts &c, uint32_t &pauses, bool &paused) noexcept;

} // namespace malum::mt6893_sched_big
