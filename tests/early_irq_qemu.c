/* SPDX-License-Identifier: MIT */
/* malum_gicv2_sleh_irq_hook (core/kernel/malum_el1_shim.c) before and after AppleARMGIC registers its handler.
 * Runs at EL1 on qemu-system-aarch64 -M virt with the MMU off. The GIC registers are plain memory, so each case
 * can set what HPPIR and IAR return. tests/test_early_irq.py builds and runs it. */
#include <stdint.h>

extern uint64_t fake_gicd_va, fake_gicc_va, fake_int_ctrl, fake_abi[];
void fake_rtclock_intr(void);
#define TRAP_ABI_VA (&fake_abi[0])
#define VMA2_GICD_VA_PTR (&fake_gicd_va)
#define VMA2_GICC_VA_PTR (&fake_gicc_va)
#define VMA2_G_INT_CTRL (&fake_int_ctrl)
#define VMA2_RTCLOCK_INTR (&fake_rtclock_intr)
#include "malum_el1_shim.c"

#define UART ((volatile uint32_t *)0x09000000UL)
#define NONE 0xffffffffu

static uint32_t gicd[0x1000 / 4], gicc[0x1000 / 4];
static uint64_t passthru[32], thread[64], cpu_data[80];
static unsigned timer_calls;
uint64_t fake_gicd_va, fake_gicc_va, fake_int_ctrl, fake_abi[64];

void fake_rtclock_intr(void) {
    timer_calls++;
}

static void print(const char *s) {
    for (; *s; ++s)
        *UART = (uint32_t)*s;
}

struct irq_case {
    const char *name;
    uint32_t intid;
    int controller, handler;    /* gInterruptController exists; AppleARMGIC has registered */
    int dispatched;             /* the hook hands the interrupt to the controller */
    uint32_t eoi, masked_intid; /* NONE: must not be written */
    unsigned timer;
};

static const struct irq_case cases[] = {
    {"spurious, no controller", 1023, 0, 0, 0, NONE, NONE, 0},
    {"spurious, no handler yet", 1023, 1, 0, 0, NONE, NONE, 0},
    {"spurious, handler", 1023, 1, 1, 1, NONE, NONE, 0},
    {"timer, no handler yet", 27, 1, 0, 0, 27, NONE, 1},
    {"timer, handler", 27, 1, 1, 0, 27, NONE, 1},
    {"SGI, no handler yet", 1, 1, 0, 0, 1, NONE, 0},
    {"PPI 30, no handler yet", 30, 1, 0, 0, 30, 30, 0},
    {"SPI, no controller", 100, 0, 0, 0, 100, 100, 0},
    {"SPI, no handler yet", 100, 1, 0, 0, 100, 100, 0},
    {"SPI, handler", 100, 1, 1, 1, NONE, NONE, 0},
};

#ifdef TEST_GICV3
/* The virtual timer on QEMU's own GICv3, before and after the driver registers. The distributor that the hook sees says that it
 * has two security states, as the MT6893's does and QEMU's without EL3 does not; the kernel's second pointer holds the
 * redistributors, as on every GICv3. */
#define GICD ((volatile uint32_t *)0x08000000UL)
#define GICR ((volatile uint32_t *)0x080a0000UL)
static unsigned test_gicv3(void) {
    unsigned bad = 0;
    GICD[0] = 0x12;               /* affinity routing, group 1 */
    GICR[0x14 / 4] = 0;           /* GICR_WAKER: awake */
    while (GICR[0x14 / 4] & 4u) {}
    GICR[0x10080 / 4] = ~0u;      /* GICR_IGROUPR0 */
    GICR[0x10100 / 4] = 1u << 27; /* GICR_ISENABLER0 */
    __asm__ volatile("msr S3_0_C12_C12_5, %0\nisb\nmsr S3_0_C4_C6_0, %1\nmsr S3_0_C12_C12_7, %2\nisb" /* SRE, PMR, IGRPEN1 */
                     ::"r"(7ul), "r"(0xfful), "r"(1ul));
    fake_gicd_va = (uint64_t)gicd;
    fake_gicc_va = (uint64_t)GICR;
    gicd[0] = 0; /* GICD_CTLR.DS */
    for (int controller = 0; controller < 2; ++controller) {
        uint64_t left = 0;
        fake_int_ctrl = controller ? (uint64_t)passthru : 0;
        passthru[PASSTHRU_HANDLER_OFF / 8] = 0x1234;
        timer_calls = 0;
        __asm__ volatile("msr cntv_tval_el0, xzr\nmsr cntv_ctl_el0, %0\nisb" ::"r"(1ul));
        do __asm__ volatile("mrs %0, isr_el1" : "=r"(left));
        while (!(left & 0x80u));
        const uint64_t ret = malum_gicv2_sleh_irq_hook();
        __asm__ volatile("msr cntv_ctl_el0, xzr\nisb\nmrs %0, S3_0_C12_C11_3" : "=r"(left)); /* ICC_RPR_EL1 */
        const int ok = ret == 0 && timer_calls == 1 && (left & 0xffu) == 0xffu; /* 0xff: nothing is active any more */
        print(ok ? "ok   " : "FAIL ");
        print(controller ? "GICv3 timer, handler\n" : "GICv3 timer, no controller\n");
        bad += !ok;
    }
    return bad;
}
#endif

void test_main(void) {
    unsigned bad = 0;
    __asm__ volatile("msr tpidr_el1, %0" ::"r"(thread));
    thread[408 / 8] = (uint64_t)cpu_data;
#ifdef TEST_GICV3
    bad = test_gicv3();
#else
    fake_gicd_va = (uint64_t)gicd;
    fake_gicc_va = (uint64_t)gicc;
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        const struct irq_case *c = &cases[i];
        for (unsigned r = 0; r < 32; ++r)
            gicd[0x180 / 4 + r] = 0;
        gicc[0x018 / 4] = gicc[0x00c / 4] = c->intid;
        gicc[0x010 / 4] = NONE;
        passthru[PASSTHRU_HANDLER_OFF / 8] = c->handler ? 0x1234 : 0;
        fake_int_ctrl = c->controller ? (uint64_t)passthru : 0;
        timer_calls = 0;
        const uint64_t ret = malum_gicv2_sleh_irq_hook();
        int ok = ret == (c->dispatched ? (uint64_t)passthru : 0) && gicc[0x010 / 4] == c->eoi &&
                 timer_calls == c->timer;
        for (unsigned r = 0; r < 32; ++r)
            ok &= gicd[0x180 / 4 + r] == (c->masked_intid / 32 == r ? 1u << (c->masked_intid % 32) : 0);
        print(ok ? "ok   " : "FAIL ");
        print(c->name);
        print("\n");
        bad += !ok;
    }
#endif
    print(bad ? "early_irq: FAIL\n" : "early_irq: PASS\n");
    register uint64_t x0 __asm__("x0") = 0x84000008; /* PSCI SYSTEM_OFF */
    __asm__ volatile("hvc #0" : "+r"(x0));
}

__asm__(".section .text.boot, \"ax\"\n.global _start\n_start:\n"
        "adrp x0, stack_top\nadd x0, x0, :lo12:stack_top\nmov sp, x0\nbl test_main\n1: wfi\nb 1b\n"
        ".bss\n.balign 16\n.space 16384\nstack_top:\n.text\n");
