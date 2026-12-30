/* SPDX-License-Identifier: MIT
 *
 * The cores after the first one. In place of an EL2 stub, cave.S calls core_on() for the kernel's PSCI CPU_ON, and the
 * firmware starts the new core in cave.S's core_entry, which calls core_main() and then goes to the kernel's own entry
 * for secondary cores. Only .text of this file reaches the kernelcache: no static data. */
#include "cores.h"

#define HIDDEN __attribute__((visibility("hidden")))
extern const uint8_t core_entry[] HIDDEN, low_reset_vector[] HIDDEN;
extern volatile uint64_t reset_handler_data[] HIDDEN; /* +8: physical address of CpuDataEntries */
extern uint8_t kernel_boot_args[] HIDDEN, kernel_boot_tables[] HIDDEN, kernel_ttep[] HIDDEN;
extern uint64_t g_cores_va HIDDEN; /* set by cave.S's ramlog_init */
#define PSCI_CPU_ON 0xc4000003UL
#define PSCI_DENIED (-3L)

static int64_t psci(int smc, uint64_t fn, uint64_t a, uint64_t b, uint64_t c) {
    register uint64_t x0 __asm__("x0") = fn, x1 __asm__("x1") = a, x2 __asm__("x2") = b, x3 __asm__("x3") = c;
#define CLOBBERS                                                                                             \
    "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory"
    if (smc)
        __asm__ volatile("smc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)::CLOBBERS);
    else
        __asm__ volatile("hvc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)::CLOBBERS);
    return (int64_t)x0;
}

static void clean(const volatile void *at, uint64_t size) {
    for (uint64_t p = (uint64_t)at & ~63UL; p < (uint64_t)at + size; p += 64)
        __asm__ volatile("dc civac, %0" ::"r"(p));
}

/* The new core reads all of this before it turns its caches on. */
static void clean_start_data(uint64_t delta) {
    clean(reset_handler_data, 0x100);
    clean(kernel_boot_args, 0x1000);
    clean(kernel_boot_tables, 0x20000);
    clean(kernel_ttep, 0x100);
    const volatile uint64_t *const entries = (const volatile uint64_t *)(reset_handler_data[1] + delta);
    clean(entries, 32 * 16);
    for (uint32_t i = 0; i < 32; ++i) /* physical, virtual address of each core's cpu_data */
        if (entries[i * 2]) clean((const volatile void *)entries[i * 2 + 1], 0x1000);
    __asm__ volatile("dsb sy");
}

HIDDEN int64_t core_on(uint64_t mpidr, uint64_t entry) {
    const uint64_t page = g_cores_va;
    volatile uint64_t *const head = (volatile uint64_t *)page;
    if (!page) return PSCI_DENIED;
    const uint64_t core = mpidr >> head[CH_SHIFT];
    if (head[CH_MAGIC] != CORES_MAGIC || core >= CORES_MAX || core << head[CH_SHIFT] != mpidr ||
        !(head[CH_MASK] >> core & 1))
        return PSCI_DENIED;
    const uint64_t delta = (uint64_t)low_reset_vector - entry;
    clean_start_data(delta);
    volatile uint64_t *const r = CORE_RECORD(page, core);
    head[CH_ENTRY] = entry; /* not as PSCI's context ID: the hypervisor is in between */
    r[CR_ASKED] = ticks();
    const int64_t answer = psci((int)head[CH_SMC], PSCI_CPU_ON, mpidr, (uint64_t)core_entry - delta, 0);
    r[CR_ANSWER] = (uint64_t)answer;
    __asm__ volatile("dsb sy");
    return answer;
}

/* Linux tells the clock firmware that a cluster is off once its last core has stopped, and that it is on when the first one
 * runs again. The same here, in the same order: announce the cluster once, then ask for the row that is not above CH_MHZ. */
static void start_clock(volatile uint64_t *head, uint32_t cluster, uint64_t mhz) {
    const uint64_t sram = head[CH_CSRAM_PA];
    if (!mhz || !clock_usable(sram, cluster)) return;
    const uint32_t row = clock_row(sram, cluster, mhz);
    if (row == CLOCK_KEEP) return;
    uint64_t freq;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
    if (!(head[CH_CLUSTERS] >> cluster & 1)) {
        head[CH_CLUSTERS] |= 1UL << cluster;
        clock_write(sram, CLOCK_POWER(cluster), CLOCK_ON);
        for (const uint64_t from = ticks(); ticks() - from < freq / 50;) /* 20 ms */
            if (!clock_read(sram, CLOCK_POWER(cluster))) break;
    }
    clock_write(sram, CLOCK_WANTED(cluster), row);
    for (const uint64_t from = ticks(); ticks() - from < freq / 20;) /* 50 ms */
        if (clock_read(sram, CLOCK_NOW(cluster)) == row) break;
}

/* On the new core, MMU and caches off, on a small stack in the page. */
HIDDEN void core_main(uint32_t core, uint64_t sctlr) {
    volatile uint64_t *const head = (volatile uint64_t *)CORES_PA, *const r = CORE_RECORD(CORES_PA, core);
    r[CR_ENTERED] = ticks();
    r[CR_STAGE] = CORE_ARRIVED;
    describe_core(r);
    r[CR_SCTLR] = sctlr;
    r[CR_OFFSET] = COUNTERS_UNREAD;
    __asm__ volatile("dsb sy");
    r[CR_OFFSET] = (uint64_t)counter_offset();
    if (!same_time((int64_t)r[CR_OFFSET], (int64_t)CORE_RECORD(CORES_PA, head[CH_BOOT])[CR_OFFSET],
                   r[CR_FREQ])) {
        r[CR_STAGE] = CORE_REFUSED; /* the kernel panics after a second: this core did not come */
        for (;;)
            __asm__ volatile("dsb sy\n wfi");
    }
    if (head[CH_GICR_PA]) { /* Linux's private interrupts: off, and forgotten */
        volatile uint32_t *const sgi = (volatile uint32_t *)(head[CH_GICR_PA] + core * 0x20000UL + 0x10000UL);
        r[CR_GIC] = (uint64_t)sgi[0x100 / 4] << 32 | sgi[0x200 / 4];
        sgi[0x180 / 4] = 0xffffffff;
        __asm__ volatile("dsb sy");
        for (uint32_t n = 0;
             n < 100000 && *(volatile uint32_t *)(head[CH_GICR_PA] + core * 0x20000UL) >> 3 & 1; ++n) {
        }
        sgi[0x280 / 4] = 0xffffffff;
        sgi[0x380 / 4] = 0xffffffff;
        __asm__ volatile("dsb sy");
    }
    __asm__ volatile("msr cntv_ctl_el0, xzr\n msr cntp_ctl_el0, xzr\n isb");
    r[CR_STAGE] = CORE_MEASURED;
    if (head[CH_CSRAM_PA]) {
        const uint32_t cluster = core_cluster(core);
        if (cluster) start_clock(head, cluster, head[CH_MHZ] >> cluster * 16 & 0xffff);
        r[CR_CLOCK] = clock_state(head[CH_CSRAM_PA], cluster);
    }
    r[CR_STAGE] = CORE_CLOCKED;
    r[CR_KHZ] = measure_khz(r[CR_FREQ]);
    r[CR_CYCLES_KHZ] = measure_cycles_khz(r[CR_FREQ]);
    r[CR_LEFT] = ticks();
    r[CR_STAGE] = CORE_LEFT;
    __asm__ volatile("dsb sy");
}
