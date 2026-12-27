/* Puts the macOS kernel, device tree, trust cache, boot_args and RAM disk where they belong and starts the kernel.
 * Runs from the kexec image, MMU and caches off. Its messages open the RAM console that the kernel continues. */
#include <stdint.h>
#include "ramlog.h"

struct part { uint64_t offset, dest, size; };       /* offset from _start */
struct table {
    uint64_t magic, entry, boot_args, count;
    uint64_t run_s, test, test_s;                   /* seconds from the loader's start; test: RL_TEST_* */
    uint64_t time;                                  /* Unix time of the build */
    struct part part[8];
};
extern const struct table payload __attribute__((visibility("hidden"))); /* appended by pack.py */
extern void enter_kernel(uint64_t entry, uint64_t boot_args) __attribute__((noreturn));

#define FIELD(at) (*(volatile uint64_t *)(LOG_PA + (at)))
#define WDT_S 31u                                   /* the longest the watchdog can wait */
#define LOG_MAGIC 0x474f4c3339383654ULL             /* "T6893LOG", little endian */

static void clean_invalidate(uint64_t at, uint64_t size) {
    uint64_t ctr;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const uint64_t line = 4ULL << ((ctr >> 16) & 15);
    for (uint64_t p = at & ~(line - 1); p < at + size; p += line) __asm__ volatile("dc civac, %0" :: "r"(p));
    __asm__ volatile("dsb sy");
}

static void put(char c) {
    const uint64_t n = FIELD(RL_COUNT);
    if (n < FIELD(RL_SIZE)) {
        ((volatile char *)LOG_PA)[RL_TEXT + n] = c;
        FIELD(RL_COUNT) = n + 1;
    }
    __asm__ volatile("dsb sy");
}
static void puts_(const char *s) { while (*s) put(*s++); }
static void hex(uint64_t v) {
    puts_("0x");
    int shift = 60;
    while (shift && !(v >> shift)) shift -= 4;
    for (; shift >= 0; shift -= 4) put("0123456789abcdef"[(v >> shift) & 15]);
}

/* TOPRGU. For QEMU, WDT_PA is a page of RAM. */
static void wdt(uint32_t reg, uint32_t v) { *(volatile uint32_t *)(WDT_PA + reg) = v; __asm__ volatile("dsb sy"); }
static void __attribute__((noreturn)) stop(const char *why) {
    puts_("[loader] stopped: "); puts_(why); put('\n');
    wdt(0x00, 0x22000034); wdt(0x14, 0x1209);
    for (;;) __asm__ volatile("wfe");
}

/* Turn off every interrupt that Linux left enabled. Its devices may still raise them, and until the kernel's
 * interrupt controller driver starts, nothing would ever silence a level interrupt. */
#ifdef GICD_PA
static void quiet_gic(void) {
    volatile uint32_t *const gicd = (volatile uint32_t *)GICD_PA;
    volatile uint32_t *const sgi = (volatile uint32_t *)(GICR_PA + 0x10000); /* the boot CPU's redistributor */
    const uint32_t banks = (gicd[1] & 31) + 1;
    uint32_t enabled = 0, pending = 0;
    puts_("[loader] interrupts enabled and pending:");
    for (uint32_t i = 0; i < banks; ++i) {
        volatile uint32_t *const r = i ? gicd : sgi;
        const uint32_t on = r[0x100 / 4 + i], both = on & r[0x200 / 4 + i];
        for (uint32_t b = 0; b < 32; ++b) {
            enabled += on >> b & 1;
            if (both >> b & 1) { ++pending; put(' '); hex(i * 32 + b); }
        }
        r[0x180 / 4 + i] = 0xffffffff;              /* ICENABLER, then ICPENDR and ICACTIVER */
        __asm__ volatile("dsb sy");
        /* Until the disable has taken effect: GICD_CTLR.RWP, or GICR_CTLR.RWP for the first bank. */
        for (uint32_t n = 0; n < 100000; ++n)
            if (!(i ? gicd[0] >> 31 : *(volatile uint32_t *)GICR_PA >> 3 & 1)) break;
        r[0x280 / 4 + i] = 0xffffffff;
        r[0x380 / 4 + i] = 0xffffffff;
    }
    __asm__ volatile("dsb sy");
    puts_(" ("); hex(pending); puts_(" of "); hex(enabled); puts_(")\n");
}
#endif

#ifdef TRACE_PA
/* Hidden, as payload is: a GOT entry would hold the address before relocation. */
extern void monitor_entry(void) __attribute__((visibility("hidden")));
/* Second core: keep copying the kernel's trace records (trace.S) next to the console. It starts from zero, so
 * records of a former boot are not mistaken for new ones. */
void __attribute__((noreturn)) monitor_main(void) {
    volatile uint64_t *from = (volatile uint64_t *)TRACE_PA, *to = (volatile uint64_t *)(LOG_PA + LOG_SIZE);
    for (uint64_t beat = 1;; ++beat) {
        for (uint64_t i = 0; i < TRACE_SIZE / 8; ++i) to[i] = from[i];
#ifdef GICD_PA
        /* The boot CPU's interrupt state, as one more record. */
        volatile uint32_t *const gicd = (volatile uint32_t *)GICD_PA;
        volatile uint32_t *const sgi = (volatile uint32_t *)(GICR_PA + 0x10000);
        volatile uint64_t *const r = to + 0x3000 / 8;
        r[0] = 40;
        r[1] = (uint64_t)gicd[0] << 32 | *(volatile uint32_t *)(GICR_PA + 0x14);  /* GICD_CTLR, GICR_WAKER */
        r[2] = (uint64_t)sgi[0x080 / 4] << 32 | sgi[0x100 / 4];                   /* group, enabled */
        r[3] = (uint64_t)sgi[0x200 / 4] << 32 | sgi[0x300 / 4];                   /* pending, active */
        r[4] = sgi[0x400 / 4];                                                    /* priority of SGI 0 to 3 */
        r[5] = sgi[0x418 / 4];                                                    /* and of PPI 24 to 27 */
#endif
        FIELD(RL_BEATS) = beat;
        __asm__ volatile("dsb sy");
    }
}

static void start_monitor(void) {
    clean_invalidate(TRACE_PA, TRACE_SIZE);
    for (uint64_t i = 0; i < TRACE_SIZE / 8; ++i) ((volatile uint64_t *)TRACE_PA)[i] = 0;
    /* Set after the call above, which would overwrite them. */
    register uint64_t x0 __asm__("x0") = 0xc4000003, x1 __asm__("x1") = MONITOR_MPIDR;
    register uint64_t x2 __asm__("x2") = (uint64_t)&monitor_entry, x3 __asm__("x3") = 0;
    __asm__ volatile("dsb sy\n" PSCI " #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3) :: "x4", "x5", "x6", "x7", "x8",
                     "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
    puts_("[loader] monitor core: "); hex(x0); put('\n');
}
#endif

/* The value of "macos.time=" in the kernel command line that kexec put in the device tree, or 0. Searches the bytes of
 * the tree, since nothing else in it looks like that. */
static uint64_t command_line_time(uint64_t fdt) {
    static const char key[] = "macos.time=";
    const uint8_t *p = (const uint8_t *)fdt;
    if (!fdt || fdt & 7 || *(const uint32_t *)fdt != 0xedfe0dd0) return 0;
    const uint32_t size = __builtin_bswap32(((const uint32_t *)fdt)[1]);
    if (size > 0x200000) return 0;
    for (const uint8_t *const end = p + size - sizeof key; p < end; ++p) {
        uint32_t n = 0;
        while (n < sizeof key - 1 && p[n] == key[n]) ++n;
        if (n < sizeof key - 1) continue;
        uint64_t v = 0;
        for (p += n; p < end && *p >= '0' && *p <= '9' && v < 1ULL << 32; ++p) v = v * 10 + (*p - '0');
        return v;
    }
    return 0;
}

/* The page that stands in for a PL031: ApplePL031RTC reads the time from +0 when it starts. */
static void set_clock(uint64_t fdt, uint64_t start, uint64_t freq) {
    uint64_t now, time = command_line_time(fdt);
    puts_(time ? "[loader] time from the command line: " : "[loader] time of the build: ");
    if (!time) time = payload.time;
    __asm__ volatile("isb\n mrs %0, cntvct_el0" : "=r"(now));
    time += (now - start) / freq;
    hex(time); put('\n');
    clean_invalidate(RTC_PA, RTC_SIZE);
    for (uint64_t i = 0; i < RTC_SIZE; i += 8) *(volatile uint64_t *)(RTC_PA + i) = 0;
    *(volatile uint32_t *)RTC_PA = (uint32_t)time;
}

void loader_main(uint64_t base, uint64_t fdt) {
    /* Plain reset, restart without the power key: a hang comes back to Linux with its log. */
    wdt(0x04, (WDT_S * 64) << 5 | 8u); wdt(0x08, 0x1971); wdt(0x00, 0x22000035);
    uint64_t start;
    __asm__ volatile("isb\n mrs %0, cntvct_el0" : "=r"(start));
    clean_invalidate(LOG_PA, LOG_SIZE);
    for (uint64_t i = 0; i < LOG_SIZE; i += 8) FIELD(i) = 0;
    FIELD(RL_SIZE) = LOG_SIZE - RL_TEXT;
    FIELD(RL_MAGIC) = LOG_MAGIC;
    uint64_t el, midr, mpidr, freq;
    __asm__ volatile("mrs %0, CurrentEL" : "=r"(el));
    __asm__ volatile("mrs %0, midr_el1" : "=r"(midr));
    __asm__ volatile("mrs %0, mpidr_el1" : "=r"(mpidr));
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
    puts_("[loader] at "); hex(base); puts_(" fdt "); hex(fdt); puts_(" EL"); put((char)('0' + (el >> 2)));
    puts_(" MIDR "); hex(midr); puts_(" MPIDR "); hex(mpidr); puts_(" timer "); hex(freq); put('\n');
    if (el >> 2 != 1) stop("not at EL1");
    if (payload.magic != LOG_MAGIC || payload.count > 8) stop("no payload table");
    const uint64_t end = base + IMAGE_SIZE;
    for (uint64_t i = 0; i < payload.count; ++i) {
        const struct part *p = &payload.part[i];
        if (p->dest < end && base < p->dest + p->size) stop("the image overlaps its destination");
    }
    for (uint64_t i = 0; i < payload.count; ++i) {
        const struct part *p = &payload.part[i];
        const uint64_t *from = (const uint64_t *)(base + p->offset);
        uint64_t *to = (uint64_t *)p->dest;
        puts_("[loader] "); hex(p->size); puts_(" bytes to "); hex(p->dest);
        clean_invalidate(p->dest, p->size);         /* Linux may have left dirty lines here */
        uint64_t sum = 0, check = 0;
        const uint64_t words = (p->size + 63) / 64 * 8;
        for (uint64_t w = 0; w < words; w += 8) {
            register uint64_t a, b, c, d;
            for (uint64_t k = 0; k < 8; k += 4) {
                __asm__ volatile("ldp %0, %1, [%4]\n ldp %2, %3, [%4, #16]\n stp %0, %1, [%5]\n stp %2, %3, [%5, #16]"
                    : "=&r"(a), "=&r"(b), "=&r"(c), "=&r"(d) : "r"(from + w + k), "r"(to + w + k) : "memory");
                sum += a ^ b ^ c ^ d;
            }
        }
        clean_invalidate(p->dest, p->size);
        for (uint64_t w = 0; w < words; w += 512) check += to[w] ^ from[w];
        puts_(" sum "); hex(sum); put('\n');
        if (check) stop("the copy differs");
    }
#ifdef GICD_PA
    quiet_gic();
#endif
#ifdef TRACE_PA
    start_monitor();
#endif
    set_clock(fdt, start, freq);
    /* The kernel restarts the watchdog (cave.S) until the run would exceed its limit. */
    if (payload.run_s > WDT_S) {
        FIELD(RL_START) = start;
        FIELD(RL_HZ) = freq;
        FIELD(RL_LAST) = start + (payload.run_s - WDT_S) * freq;
        FIELD(RL_TEST) = payload.test;
        FIELD(RL_TEST_AT) = start + payload.test_s * freq;
        FIELD(RL_WDT_PA) = WDT_PA;
    }
    puts_("[loader] run limit "); hex(payload.run_s); puts_(" s\n");
    puts_("[loader] kernel entry "); hex(payload.entry); puts_(" boot_args "); hex(payload.boot_args); put('\n');
    wdt(0x08, 0x1971);
    enter_kernel(payload.entry, payload.boot_args);
}
