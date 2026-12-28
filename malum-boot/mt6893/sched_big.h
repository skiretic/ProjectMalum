/* Which cores the kernel's scheduler tries first (sched_big.c). Decisions only: tests/mt6893_sched_big_test.cpp checks them on a Mac.
 *
 * The kernel has one set of cores and takes them for equal. choose_processor() still has two masks for each set, though, that
 * nothing sets: idle cores to try first, and idle cores to leave while another one is idle. Neither makes a thread wait, and both
 * hold only for recommended cores.
 *
 * Offsets from this kernel's code: el1_only.py checks the instructions that use them. */
#pragma once
#include <stdint.h>

#define SB_PSET_IDLE 72          /* cpu_state_map[PROCESSOR_IDLE] */
#define SB_PSET_RECOMMENDED 112
#define SB_PSET_PREFERRED 15528  /* perfcontrol_cpu_preferred_bitmask */
#define SB_PSET_LEFT 15536       /* perfcontrol_cpu_migration_bitmask */
#define SB_CPU_PSET 32
#define SB_CPU_ID 100
#define SB_THREAD_SCHED_PRI 484
#define SB_THREAD_BASE_PRI 486
#define SB_THREAD_BOUND 624      /* bound_processor */

#define SB_NORMAL 31             /* BASEPRI_DEFAULT: what is below it can wait */
#define SB_KERNEL 80             /* MINPRI_KERNEL; real-time threads are above it and have their own way to a core */
#define SB_REALTIME 97           /* BASEPRI_RTQUEUES */

/* One word that the driver writes (malum-kext/mt6893_sched_big.hpp): the big cores, the small ones << 8, and the least priority that
 * belongs on a big core << 16. 0: the kernel as it is. */
#define SB_BIG(word) ((word) & 0xffu)
#define SB_SMALL(word) ((word) >> 8 & 0xffu)
#define SB_FLOOR(word) ((int32_t)((word) >> 16 & 0xffffu))

static inline uint64_t sb_word(const void *at, uint32_t offset) {
    return *(const volatile uint64_t *)((const char *)at + offset);
}
static inline int32_t sb_priority(const void *thread, uint32_t offset) {
    return *(const volatile int16_t *)((const char *)thread + offset);
}

enum { SB_ANY, SB_ON_BIG, SB_ON_SMALL };
/* The higher of both priorities: a busy thread sinks below its base, and one that others wait for is raised above it. */
static inline int sb_place(const void *thread, uint64_t word) {
    const int32_t base = sb_priority(thread, SB_THREAD_BASE_PRI), now = sb_priority(thread, SB_THREAD_SCHED_PRI);
    const int32_t priority = now > base ? now : base;
    if (word == 0 || base >= SB_KERNEL || now >= SB_REALTIME) return SB_ANY;
    return priority >= SB_FLOOR(word) ? SB_ON_BIG : priority < SB_NORMAL ? SB_ON_SMALL : SB_ANY;
}

/* Before choose_processor(), with the set and the thread locked. */
static inline void sb_prefer(void *pset, const void *thread, uint64_t word) {
    const int place = sb_place(thread, word);
    const uint64_t big = SB_BIG(word), small = SB_SMALL(word);
    *(volatile uint64_t *)((char *)pset + SB_PSET_PREFERRED) = place == SB_ON_BIG ? big : place == SB_ON_SMALL ? small : 0;
    *(volatile uint64_t *)((char *)pset + SB_PSET_LEFT) = place == SB_ON_BIG ? small : place == SB_ON_SMALL ? big : 0;
}

/* Should the thread that runs on this small core go to a big one? Only if choose_processor() finds one idle: same locks, same
 * masks. A thread that is bound to a core stays there. */
static inline int sb_should_leave(const void *processor, const void *thread, uint64_t word) {
    const void *const pset = *(const void *const volatile *)((const char *)processor + SB_CPU_PSET);
    const uint32_t cpu = *(const volatile uint32_t *)((const char *)processor + SB_CPU_ID);
    if (cpu >= 8 || (SB_SMALL(word) >> cpu & 1) == 0 || sb_word(thread, SB_THREAD_BOUND) != 0) return 0;
    if (sb_place(thread, word) != SB_ON_BIG) return 0;
    return (sb_word(pset, SB_PSET_IDLE) & sb_word(pset, SB_PSET_RECOMMENDED) & SB_BIG(word)) != 0;
}
