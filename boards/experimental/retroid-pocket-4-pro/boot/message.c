/* SPDX-License-Identifier: MIT
 *
 * The EL1 shim's messages (malum_el1_shim.c), which the EL2 stub prints on other targets. cave.S calls this for HVC
 * 0x7777xxxx with every register saved. The result goes to the RAM console, and so to read_log.py.
 * Nothing is static data: only .text of this file reaches the kernelcache, so the state is in the console's page. */
#include <stdint.h>
#include "ramlog.h"

#define HIDDEN __attribute__((visibility("hidden")))
extern volatile uint64_t *g_pl011_base HIDDEN; /* the console's page once the kernel has mapped it */
extern const char message_unknown[] HIDDEN, message_name[] HIDDEN, message_crumb[] HIDDEN;
extern const char storm_text[] HIDDEN, storm_panic[] HIDDEN;
extern volatile uint32_t *g_gicd_va HIDDEN;
extern void panic(const char *text, ...) __attribute__((noreturn)) HIDDEN;
extern void ramlog_td0(uint32_t c) HIDDEN;
extern int proc_selfpid(void) HIDDEN;
extern void proc_selfname(char *name, int size) HIDDEN;

enum { UNKNOWN = 1, PAGE_REWRITTEN = 2, CRUMB = 3 };
#define CRUMBS_SHOWN 16u
#define STORM 4096u /* the same message about the same interrupt, so often within a second */
#define READ(reg)                                                                                            \
    ({                                                                                                       \
        uint64_t v_;                                                                                         \
        __asm__ volatile("mrs %0, " reg : "=r"(v_));                                                         \
        v_;                                                                                                  \
    })

static void put(const char *s) {
    while (*s)
        ramlog_td0((uint8_t)*s++);
}
static void put_hex(uint64_t v) {
    int shift = 60;
    while (shift && !(v >> shift))
        shift -= 4;
    for (; shift >= 0; shift -= 4) {
        const uint32_t digit = (uint32_t)(v >> shift) & 15u;
        ramlog_td0(digit < 10u ? '0' + digit : 'a' + digit - 10u);
    }
}
static void newline(void) {
    ramlog_td0('\r');
    ramlog_td0('\n');
}

/* Whether this instruction is new. The table keeps the first ones; when it is full, all others count as new. */
static int remember(volatile uint32_t *seen, uint32_t insn) {
    for (uint32_t i = 0; i < RL_SEEN_WORDS; ++i) {
        if (seen[i] == insn) return 0;
        if (!seen[i]) {
            seen[i] = insn;
            return 1;
        }
    }
    return 1;
}

/* An interrupt that comes back at once each time: the core never gets to anything else. Say what the interrupt controller has,
 * once, and panic. The messages 0x62xx to 0x64xx are about an interrupt, number (or core) first. */
static void storm(volatile uint64_t *page, uint64_t id, uint64_t number) {
    if (id < 0x6200u || id > 0x64ffu) return;
    const uint64_t key = (id << 16 | (number & 0xffffu)) << 32, now = READ("cntvct_el0"),
                   last = page[RL_STORM / 8];
    if ((last ^ key) >> 32 || now - page[RL_STORM_AT / 8] > READ("cntfrq_el0")) {
        page[RL_STORM / 8] = key | 1u;
        page[RL_STORM_AT / 8] = now;
        return;
    }
    page[RL_STORM / 8] = last + 1u;
    if ((uint32_t)last + 1u != STORM) return;
    const uint64_t pending = READ("S3_0_C12_C12_2"); /* ICC_HPPIR1_EL1 */
    const uint32_t n = (uint32_t)(id == 0x6200u && number ? number : pending) & 0x3ffu;
    volatile uint32_t *const gicd = g_gicd_va;
    const uint64_t value[] = {id << 16 | (number & 0xffffu),
                              READ("mpidr_el1"),
                              pending,
                              READ("S3_0_C12_C11_3"),
                              READ("S3_0_C4_C6_0"), /* ICC_RPR_EL1, ICC_PMR_EL1 */
                              READ("cntv_ctl_el0"),
                              READ("isr_el1"),
                              gicd ? gicd[0] : 0,
                              gicd ? gicd[0x080 / 4 + n / 32] : 0,
                              gicd ? gicd[0x100 / 4 + n / 32] : 0,
                              gicd ? gicd[0x200 / 4 + n / 32] : 0,
                              gicd ? gicd[0x300 / 4 + n / 32] : 0};
    const char *text = storm_text;
    for (uint32_t i = 0; i < sizeof value / sizeof *value; ++i) {
        put(text), put_hex(value[i]);
        while (*text++) {
        }
    }
    newline();
    panic(storm_panic);
}

HIDDEN void shim_message(uint32_t kind, uint64_t a, uint64_t b, uint64_t c) {
    volatile uint64_t *const page = g_pl011_base;
    if (!page) return;
    if (kind == PAGE_REWRITTEN) {
        page[RL_REWRITTEN / 8] += 1;
    } else if (kind == CRUMB) {
        storm(page, a, b);
        if (page[RL_CRUMBS / 8]++ >= CRUMBS_SHOWN) return;
        put(message_crumb);
        put_hex(a), ramlog_td0(' '), put_hex(b), ramlog_td0(' '), put_hex(c);
        newline();
    } else if (kind == UNKNOWN) { /* the program gets SIGILL now */
        page[RL_UNKNOWN / 8] += 1;
        if (!remember((volatile uint32_t *)page + RL_SEEN / 4, (uint32_t)b)) return;
        char name[33];
        name[0] = 0;
        proc_selfname(name, sizeof name);
        put(message_unknown);
        put_hex(b), ramlog_td0(' '), put_hex(a), ramlog_td0(' '), put_hex(c);
        put(message_name);
        put_hex((uint32_t)proc_selfpid()), ramlog_td0(' '), put(name);
        newline();
    }
}
