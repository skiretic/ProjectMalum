/* SPDX-License-Identifier: MIT
 *
 * The page about the CPU cores, behind the RAM console: what the loader chose, then one record for each core, which the
 * core fills in itself before it enters the kernel. Shared by the loader (cores.c), the code in the kernelcache
 * (secondary.c) and read_log.py, which has its own copy of the offsets. All accesses are 64 bits wide.
 *
 * Core number: position in the MPIDR, 0 to 7. On the MT6893 0 to 3 are Cortex-A55, 4 to 6 and 7 the two A78 clusters.
 *
 * The clock firmware's memory: sources in drivers/experimental/mt6893/mt6893_clock_start.cpp. */
#ifndef MT6893_CORES_H
#define MT6893_CORES_H
#include <stdint.h>

#define CORES_PA 0x2000fd000UL /* pack.py keeps it free */
#define CORES_MAX 8u
#define CORES_MAGIC 0x5345524f43383654ULL /* "T68CORES", little endian */
enum {
    CH_MAGIC,
    CH_SMC,
    CH_GICR_PA,
    CH_SHIFT,
    CH_MASK,
    CH_CSRAM_PA,
    CH_MHZ,
    CH_BOOT,
    CH_ENTRY,
    CH_CLUSTERS, /* bit: this cluster has been announced */
    CH_ROWS
};
/* by drivers/experimental/mt6893/mt6893_clock.cpp, see CORE_ROWS */ /* the page's first words */
/* The rows that macOS asked for last, by cluster, and whether it had given up going faster. */
#define CORE_ROWS(a, b, c, latched)                                                                          \
    (1UL << 63 | (uint64_t)(latched) << 24 | (uint64_t)(c) << 16 | (uint64_t)(b) << 8 | (a))
#define CORE_RECORD(base, core) ((volatile uint64_t *)((base) + 0x100UL + (core) * 0x100UL))
#define CORE_STACK_TOP(base, core) ((base) + 0xa00UL + ((core) + 1) * 0x200UL)
enum {
    CR_ASKED = 1, /* CNTVCT when the kernel asked for the core */
    CR_ANSWER,    /* the firmware's answer: 0 is success */
    CR_STAGE,     /* CORE_*: how far the core got */
    CR_ENTERED,
    CR_LEFT, /* CNTVCT when it arrived and when it went on to the kernel */
    CR_EL,
    CR_SCTLR,
    CR_FREQ, /* as the firmware left them */
    CR_GIC,  /* private interrupts from before: enabled << 32 | pending */
    CR_KHZ,  /* measured, not asked for */
    CR_ID,   /* MIDR, MPIDR, REVIDR, CTR, CLIDR, PFR0, PFR1, ISAR0, ISAR1, MMFR0, MMFR1, MMFR2 */
    CR_ID_COUNT = 12,
    CR_CLOCK = CR_ID + CR_ID_COUNT, /* what the clock firmware says: see clock_state() */
    CR_SWITCHES,                    /* thread switches so far, updated once a second by cave.S */
    CR_OFFSET,                      /* counter_offset(), COUNTERS_UNREAD while it is being read */
    CR_CYCLES_KHZ,                  /* the clock by the cycle counter, 0 if that does not run */
    CR_LOOP /* timer ticks for CORE_LOOP additions inside the running kernel, by cave.S */
};
#define CORE_LOOP (2048u * 64u)
enum { CORE_ARRIVED = 1, CORE_MEASURED, CORE_CLOCKED, CORE_LEFT, CORE_REFUSED };
#define COUNTERS_UNREAD (1UL << 63)

/* The clock firmware (MCUPM) reads its requests from this SRAM. Linux has started it, with the table of clocks and
 * voltages that it uses itself. Here a request only ever names a row of that table, so no other voltage can result.
 * Rows go from the fastest to the slowest: MHz in the lower half, voltage in 6.25 mV steps in the upper one. */
#define CLOCK_ROWS 16u
#define CLOCK_TABLE(cluster) (0x10u + (cluster) * 0x90u)
#define CLOCK_NOW(cluster) (0x354u + (cluster) * 4u)
#define CLOCK_WANTED(cluster) (0x37cu + (cluster) * 4u)
#define CLOCK_KHZ(cluster) (0x11e0u + (cluster) * 4u)
#define CLOCK_POWER(cluster) (0x1224u + (cluster) * 4u)
#define CLOCK_ON                                                                                             \
    0x43434f4eu /* a message: the firmware clears it within milliseconds, when it has acted on it */
#define CLOCK_OFF 0x43434f46u
enum { POWER_OFF_ASKED, POWER_ON_ASKED, POWER_ODD, POWER_SETTLED };
#define CLOCK_KEEP 0xffu
#define MAX_VOLT_STEPS 176u /* 1.1 V. Linux's highest is 1.05 V, and at most 8 steps more below 18 C */

static inline uint32_t clock_read(uint64_t sram, uint32_t at) {
    return *(volatile uint32_t *)(sram + at);
}
static inline void clock_write(uint64_t sram, uint32_t at, uint32_t v) {
    *(volatile uint32_t *)(sram + at) = v;
    __asm__ volatile("dsb sy");
}
static inline uint32_t core_cluster(uint32_t core) {
    return core < 4 ? 0 : core < 7 ? 1 : 2;
}
static inline uint64_t ticks(void) {
    uint64_t t;
    __asm__ volatile("isb\n mrs %0, cntvct_el0" : "=r"(t));
    return t;
}

/* CNTPCT - CNTVCT: what the hypervisor subtracts, CNTVOFF_EL2. The kernel compares CNTVCT values of different cores, so it
 * has to be the same on all of them. The reads are not simultaneous and CNTPCT comes second: the smallest difference is
 * the closest. */
static inline int64_t counter_offset(void) {
    int64_t least = INT64_MAX;
    for (uint32_t i = 0; i < 64; ++i) {
        uint64_t virt, phys;
        __asm__ volatile("isb\n mrs %0, cntvct_el0\n isb\n mrs %1, cntpct_el0" : "=r"(virt), "=r"(phys));
        if ((int64_t)(phys - virt) < least) least = (int64_t)(phys - virt);
    }
    return least;
}

/* Up to a microsecond is the reading's own. */
static inline int same_time(int64_t a, int64_t b, uint64_t freq) {
    const uint64_t apart = a > b ? (uint64_t)a - (uint64_t)b : (uint64_t)b - (uint64_t)a;
    return apart <= freq / 1000000;
}

/* Wanted row, current row, power mark (POWER_*) and kHz, as the firmware reports them. */
static inline uint64_t clock_state(uint64_t sram, uint32_t cluster) {
    const uint32_t power = clock_read(sram, CLOCK_POWER(cluster));
    return (uint64_t)clock_read(sram, CLOCK_KHZ(cluster)) << 32 |
           (uint64_t)(power == CLOCK_ON    ? POWER_ON_ASKED
                      : power == CLOCK_OFF ? POWER_OFF_ASKED
                      : power              ? POWER_ODD
                                           : POWER_SETTLED)
               << 16 |
           (clock_read(sram, CLOCK_NOW(cluster)) & 0xff) << 8 |
           (clock_read(sram, CLOCK_WANTED(cluster)) & 0xff);
}

/* Is this what Linux's driver leaves: its guard words, and a table that falls in clock and voltage? */
static inline int clock_usable(uint64_t sram, uint32_t cluster) {
    if (clock_read(sram, 0) != 0x55aa55aau || clock_read(sram, 4) != 0xaa55aa55u ||
        clock_read(sram, 8) != 0x55aa55aau || clock_read(sram, 12) != 0xaa55aa55u ||
        clock_read(sram, 0x2a0) != 0x55aa55aau)
        return 0;
    uint32_t mhz = 2601, volt = MAX_VOLT_STEPS;
    for (uint32_t i = 0; i < CLOCK_ROWS; ++i) {
        const uint32_t row = clock_read(sram, CLOCK_TABLE(cluster) + i * 4);
        if ((row & 0xffff) >= mhz || (row & 0xffff) < 400 || row >> 16 > volt || row >> 16 < 88) return 0;
        mhz = row & 0xffff;
        volt = row >> 16;
    }
    return clock_read(sram, CLOCK_WANTED(cluster)) < CLOCK_ROWS;
}

/* The fastest row that is not above mhz, or CLOCK_KEEP. */
static inline uint32_t clock_row(uint64_t sram, uint32_t cluster, uint64_t mhz) {
    for (uint32_t i = 0; i < CLOCK_ROWS; ++i)
        if ((clock_read(sram, CLOCK_TABLE(cluster) + i * 4) & 0xffff) <= mhz) return i;
    return CLOCK_KEEP;
}

/* The cycle counter against the timer over 1 ms, whatever the core does meanwhile. The A78 does not cache instructions while
 * its MMU is off, and measure_khz() then sees the memory, not the core. The counter is left as it was. */
static inline uint64_t measure_cycles_khz(uint64_t freq) {
    uint64_t control, enabled, filter, c0, c1, t0, t1;
    __asm__ volatile("mrs %0, pmcr_el0\n mrs %1, pmcntenset_el0\n mrs %2, pmccfiltr_el0"
                     : "=r"(control), "=r"(enabled), "=r"(filter));
    __asm__ volatile(
        "msr pmccfiltr_el0, xzr\n msr pmcntenset_el0, %0\n msr pmcr_el0, %1\n isb" ::"r"(1UL << 31),
        "r"((control & ~(1UL << 3)) | 1UL << 6 | 1UL)); /* every cycle, 64 bits, on */
    t0 = ticks();
    __asm__ volatile("mrs %0, pmccntr_el0" : "=r"(c0));
    do
        t1 = ticks();
    while (t1 - t0 < freq / 1000);
    __asm__ volatile("mrs %0, pmccntr_el0" : "=r"(c1));
    __asm__ volatile("msr pmcr_el0, %0\n msr pmccfiltr_el0, %1\n isb" ::"r"(control & ~6UL), "r"(filter));
    if (!(enabled >> 31 & 1)) __asm__ volatile("msr pmcntenclr_el0, %0\n isb" ::"r"(1UL << 31));
    return (c1 - c0) * freq / (t1 - t0) / 1000;
}

/* The clock of the core that runs this. Each addition waits for the one before it, on every core one cycle. Needs the
 * MMU off. The instruction cache is on meanwhile: without it, fetching would be what is measured. */
static inline uint64_t measure_khz(uint64_t freq) {
    uint64_t sctlr, x = 0, n = 4096;
    __asm__ volatile("mrs %0, sctlr_el1\n ic iallu\n dsb sy\n isb\n msr sctlr_el1, %1\n isb"
                     : "=&r"(sctlr)
                     : "r"(0x30d00800UL | 1UL << 12));
    const uint64_t from = ticks();
    __asm__ volatile("1: .rept 256\n add %0, %0, #1\n .endr\n subs %1, %1, #1\n b.ne 1b"
                     : "+r"(x), "+r"(n)::"cc");
    const uint64_t took = ticks() - from;
    __asm__ volatile("msr sctlr_el1, %0\n isb" ::"r"(sctlr));
    return took ? x * freq / took / 1000 : 0;
}

/* Everything about this core that needs no other state than its registers. */
static inline void describe_core(volatile uint64_t *r) {
    uint64_t v;
    uint32_t i = CR_ID;
#define ID(reg)                                                                                              \
    __asm__ volatile("mrs %0, " reg : "=r"(v));                                                              \
    r[i++] = v
    ID("midr_el1");
    ID("mpidr_el1");
    ID("revidr_el1");
    ID("ctr_el0");
    ID("clidr_el1");
    ID("id_aa64pfr0_el1");
    ID("id_aa64pfr1_el1");
    ID("id_aa64isar0_el1");
    ID("id_aa64isar1_el1");
    ID("id_aa64mmfr0_el1");
    ID("id_aa64mmfr1_el1");
    ID("id_aa64mmfr2_el1");
#undef ID
    __asm__ volatile("mrs %0, CurrentEL" : "=r"(v));
    r[CR_EL] = v >> 2;
    __asm__ volatile("mrs %0, sctlr_el1" : "=r"(v));
    r[CR_SCTLR] = v;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(v));
    r[CR_FREQ] = v;
}
#endif
