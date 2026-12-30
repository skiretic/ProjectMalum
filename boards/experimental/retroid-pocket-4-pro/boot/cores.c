/* SPDX-License-Identifier: MIT
 *
 * The loader's part in running several cores: which ones, and at what clock. See cores.h.
 * From the kernel command line that Linux gives kexec, instead of what pack.py was told:
 *   macos.cpus=MASK     hexadecimal, one bit for each core. The core that runs this is always in.
 *   macos.mhz=A[,B[,C]] the highest clock for the A55, A78 and fast A78 clusters. 0 leaves a cluster as it is. */
#include "loader.h"
#include "cores.h"

static uint64_t digits(const uint8_t **p, uint32_t base) {
    uint64_t v = 0;
    for (;; ++*p) {
        const uint32_t c = **p, d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : 16;
        if (d >= base || v >> 32) return v;
        v = v * base + d;
    }
}

static void show_clocks(uint64_t sram, uint32_t clusters) {
    for (uint32_t c = 0; c < clusters; ++c) {
        const uint64_t s = clock_state(sram, c);
        puts_("[loader] clock firmware, cluster ");
        hex(c);
        puts_(clock_usable(sram, c) ? ": row " : ": NOT USABLE, row ");
        hex(s >> 8 & 0xff);
        puts_(" wanted ");
        hex(s & 0xff);
        puts_(" kHz ");
        hex(s >> 32);
        puts_(" table ");
        hex(clock_read(sram, CLOCK_TABLE(c) + (s & 15) * 4));
        const uint32_t power = s >> 16 & 3;
        puts_(power == POWER_SETTLED     ? " settled\n"
              : power == POWER_ON_ASKED  ? " on asked\n"
              : power == POWER_OFF_ASKED ? " off asked\n"
                                         : " UNKNOWN STATE\n");
    }
}

void set_up_cores(uint64_t fdt, const struct cores_config *c, uint64_t freq) {
    volatile uint64_t *const head = (volatile uint64_t *)CORES_PA;
    clean_invalidate(CORES_PA, 0x3000);
    for (uint64_t i = 0; i < 0x3000 / 8; ++i)
        head[i] = 0;
    uint64_t mask = c->mask, mhz = c->mhz, mpidr;
    const uint8_t *arg = command_line(fdt, "macos.cpus=");
    if (arg && c->count > 1) mask = digits(&arg, 16);
    if ((arg = command_line(fdt, "macos.mhz="))) {
        mhz = 0;
        for (uint32_t i = 0; i < 3; ++i) {
            mhz |= (digits(&arg, 10) & 0xffff) << i * 16;
            if (*arg != ',') break;
            ++arg;
        }
    }
    __asm__ volatile("mrs %0, mpidr_el1" : "=r"(mpidr));
    const uint32_t boot = (uint32_t)((mpidr & 0xffff) >> c->shift);
    if (boot >= CORES_MAX) stop("unexpected MPIDR");
    mask = (mask & ((1UL << c->count) - 1)) | 1UL << boot;

    /* The kernel takes the first "cpus=" nodes of the device tree, whatever cores their "reg" names. */
    uint32_t used = 0;
    puts_("[loader] cores:");
    for (uint32_t pass = 0; pass < 2; ++pass) /* the boot core first: cpu0 is the one marked as running */
        for (uint32_t i = 0; i < CORES_MAX; ++i) {
            if ((i == boot) == pass || !(mask >> i & 1)) continue;
            *(volatile uint32_t *)c->reg[used++] = i << c->shift;
            puts_(" ");
            hex(i);
        }
    *(volatile uint8_t *)c->count_at = (uint8_t)('0' + used);
    puts_(", MHz limits ");
    hex(mhz);
    put('\n');

    head[CH_SMC] = c->smc;
    head[CH_GICR_PA] = c->gicr;
    head[CH_SHIFT] = c->shift;
    head[CH_MASK] = mask;
    head[CH_CSRAM_PA] = c->sram;
    head[CH_MHZ] = mhz;
    head[CH_BOOT] = boot;
    volatile uint64_t *const r = CORE_RECORD(CORES_PA, boot);
    describe_core(r);
    r[CR_OFFSET] = COUNTERS_UNREAD;
    r[CR_OFFSET] = (uint64_t)counter_offset();
    puts_("[loader] CNTPCT - CNTVCT: ");
    hex(r[CR_OFFSET]);
    puts_(" ticks\n");
    r[CR_KHZ] = measure_khz(freq);
    puts_("[loader] this core runs at ");
    hex(r[CR_KHZ]);
    puts_(" kHz\n");
    r[CR_CYCLES_KHZ] = measure_cycles_khz(freq);
    puts_("[loader] cycle counter: ");
    hex(r[CR_CYCLES_KHZ]);
    puts_(" kHz\n");
    if (c->sram) {
        show_clocks(c->sram, 3);
        const uint32_t cluster = core_cluster(boot);
        const uint64_t limit = mhz >> cluster * 16 & 0xffff;
        const uint32_t row =
            limit && clock_usable(c->sram, cluster) ? clock_row(c->sram, cluster, limit) : CLOCK_KEEP;
        if (row != CLOCK_KEEP && (clock_state(c->sram, cluster) >> 16 & 3) == POWER_SETTLED) {
            clock_write(c->sram, CLOCK_WANTED(cluster), row);
            for (const uint64_t from = ticks(); ticks() - from < freq / 10;)
                if (clock_read(c->sram, CLOCK_NOW(cluster)) == row) break;
            for (const uint64_t from = ticks(); ticks() - from < freq / 100;) {
            } /* and time for the clock itself */
            r[CR_KHZ] = measure_khz(freq);
            puts_("[loader] asked for row ");
            hex(row);
            puts_(", now ");
            hex(r[CR_KHZ]);
            puts_(" kHz\n");
            r[CR_CYCLES_KHZ] = measure_cycles_khz(freq);
            show_clocks(c->sram, 1);
        } else if (limit)
            puts_("[loader] the clock stays as it is\n");
        r[CR_CLOCK] = clock_state(c->sram, cluster);
    }
    head[CH_MAGIC] = CORES_MAGIC;
    __asm__ volatile("dsb sy");
}
