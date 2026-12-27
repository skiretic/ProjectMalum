/* Puts the macOS kernel, device tree, trust cache, boot_args and RAM disk where they belong and starts the kernel.
 * Runs from the kexec image, MMU and caches off. Its messages open the RAM console that the kernel continues. */
#include <stdint.h>
#include "loader.h"
#include "ramlog.h"
#include "rotate.h"
#include "screen.h"
#include "../../malum-kext/mt6893_fan_regs.h"

struct part { uint64_t offset, dest, size; };       /* offset from _start */
struct table {
    uint64_t magic, entry, boot_args, count;
    uint64_t run_s, test, test_s;                   /* seconds from the loader's start; test: RL_TEST_* */
    uint64_t time;                                  /* Unix time of the build */
    uint64_t screen;                                /* SCREEN_* */
    uint64_t picture, picture_va;                   /* room for the landscape picture, and where the kernel sees it */
    struct cores_config cores;
    struct part part[8];
};
extern const struct table payload __attribute__((visibility("hidden"))); /* appended by pack.py */
extern void enter_kernel(uint64_t entry, uint64_t boot_args) __attribute__((noreturn));

enum { SCREEN_OFF, SCREEN_PATTERN, SCREEN_CONSOLE, SCREEN_PORTRAIT };
#define PICTURE_SIZE ((uint64_t)PICTURE_PITCH * PICTURE_HEIGHT)
#define REG(at) (*(volatile uint32_t *)(at))
#define FIELD(at) (*(volatile uint64_t *)(LOG_PA + (at)))
#define WDT_S 31u                                   /* the longest the watchdog can wait */
#define LOG_MAGIC 0x474f4c3339383654ULL             /* "T6893LOG", little endian */

void clean_invalidate(uint64_t at, uint64_t size) {
    uint64_t ctr;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const uint64_t line = 4ULL << ((ctr >> 16) & 15);
    for (uint64_t p = at & ~(line - 1); p < at + size; p += line) __asm__ volatile("dc civac, %0" :: "r"(p));
    __asm__ volatile("dsb sy");
}

void put(char c) {
    const uint64_t n = FIELD(RL_COUNT);
    if (n < FIELD(RL_SIZE)) {
        ((volatile char *)LOG_PA)[RL_TEXT + n] = c;
        FIELD(RL_COUNT) = n + 1;
    }
    __asm__ volatile("dsb sy");
}
void puts_(const char *s) { while (*s) put(*s++); }
void hex(uint64_t v) {
    puts_("0x");
    int shift = 60;
    while (shift && !(v >> shift)) shift -= 4;
    for (; shift >= 0; shift -= 4) put("0123456789abcdef"[(v >> shift) & 15]);
}

/* TOPRGU. For QEMU, WDT_PA is a page of RAM. */
static void wdt(uint32_t reg, uint32_t v) { *(volatile uint32_t *)(WDT_PA + reg) = v; __asm__ volatile("dsb sy"); }
void stop(const char *why) {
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

#ifdef XHCI_PA
static uint64_t ticks(void) {
    uint64_t now;
    __asm__ volatile("isb\n mrs %0, cntvct_el0" : "=r"(now));
    return now;
}
#include "usb_halt.h"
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
    /* From trace.S's TRACE_AT on: the words before it belong to the shim. */
    for (uint64_t i = 7; i < TRACE_SIZE / 8; ++i) ((volatile uint64_t *)TRACE_PA)[i] = 0;
    /* Set after the call above, which would overwrite them. */
    register uint64_t x0 __asm__("x0") = 0xc4000003, x1 __asm__("x1") = MONITOR_MPIDR;
    register uint64_t x2 __asm__("x2") = (uint64_t)&monitor_entry, x3 __asm__("x3") = 0;
    __asm__ volatile("dsb sy\n" PSCI " #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3) :: "x4", "x5", "x6", "x7", "x8",
                     "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
    puts_("[loader] monitor core: "); hex(x0); put('\n');
}
#endif

/* What follows KEY in the kernel command line that kexec put in the device tree, or 0. Searches the bytes of the tree,
 * since nothing else in it looks like that. */
const uint8_t *command_line(uint64_t fdt, const char *key) {
    uint32_t length = 0;
    while (key[length]) ++length;
    const uint8_t *p = (const uint8_t *)fdt;
    if (!fdt || fdt & 7 || *(const uint32_t *)fdt != 0xedfe0dd0) return 0;
    const uint32_t size = __builtin_bswap32(((const uint32_t *)fdt)[1]);
    if (size > 0x200000 || size < 0x200) return 0;
    for (const uint8_t *const end = p + size - length - 1; p < end; ++p) {
        uint32_t n = 0;
        while (n < length && p[n] == key[n]) ++n;
        if (n == length) return p + n;
    }
    return 0;
}

static int hex_digit(uint8_t c) {
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

/* "macos.thermal=" is a record from thermal_handover.py, in hexadecimal. The kext checks it (mt6893_safety_proto.hpp);
 * here it only gets to where the kext looks, behind the clock page. After set_clock(), which clears that memory. */
static void pass_thermal(uint64_t fdt) {
    const uint64_t to = RTC_PA + 0x2000;
    const uint8_t *p = command_line(fdt, "macos.thermal=");
    uint64_t n = 0;
    for (; p && n < 0x70 && hex_digit(p[0]) >= 0 && hex_digit(p[1]) >= 0; ++n, p += 2)
        *(volatile uint8_t *)(to + 16 + n) = (uint8_t)(hex_digit(p[0]) << 4 | hex_digit(p[1]));
    *(volatile uint64_t *)(to + 8) = n;
    *(volatile uint64_t *)to = 0x444e483339383654ULL;   /* "T6893HND" */
    puts_("[loader] thermal record: "); hex(n); puts_(" bytes\n");
}

#ifdef FAN
/* Linux's shutdown has stopped the fan and cut its power. Full speed until the kext knows better. */
static void start_fan(void) {
    REG(FAN_TOPCKGEN_PA + FAN_MUX_CLEAR) = FAN_MUX_BITS;
    REG(FAN_TOPCKGEN_PA + FAN_MUX_UPDATE) = FAN_MUX_UPDATE_BIT;
    REG(FAN_INFRA_PA + FAN_GATE_RUN) = FAN_GATE_BITS;
    __asm__ volatile("dsb sy");
    if (REG(FAN_INFRA_PA + FAN_GATE_STATUS) & FAN_GATE_BITS) { puts_("[loader] the fan's clocks do not start\n"); return; }
    puts_("[loader] fan from Linux: power "); hex(REG(FAN_GPIO_PA + FAN_POWER_OUT) & FAN_POWER_BIT);
    puts_(" channels "); hex(REG(FAN_PWM_PA + FAN_PWM_ENABLE)); puts_(" control "); hex(REG(FAN_PWM_PA + FAN_PWM_CONTROL));
    puts_(" period "); hex(REG(FAN_PWM_PA + FAN_PWM_PERIOD)); puts_(" duty "); hex(REG(FAN_PWM_PA + FAN_PWM_DUTY));
    REG(FAN_GPIO_PA + FAN_POWER_OUT) |= FAN_POWER_BIT;
    REG(FAN_GPIO_PA + FAN_POWER_DIR) |= FAN_POWER_BIT;
    REG(FAN_GPIO_PA + FAN_POWER_MODE) &= ~FAN_POWER_MODE_MASK;
    REG(FAN_GPIO_PA + FAN_PIN_MODE) = (REG(FAN_GPIO_PA + FAN_PIN_MODE) & ~FAN_PIN_MODE_MASK) | FAN_PIN_MODE_PWM;
    REG(FAN_PWM_PA + FAN_PWM_ENABLE) |= FAN_PWM_CHANNEL;
    REG(FAN_PWM_PA + FAN_PWM_CRYSTAL) = 0;
    REG(FAN_PWM_PA + FAN_PWM_CONTROL) = FAN_PWM_CONTROL_VALUE;
    REG(FAN_PWM_PA + FAN_PWM_PERIOD) = FAN_PERIOD_TICKS - 1;
    REG(FAN_PWM_PA + FAN_PWM_DUTY) = FAN_PERIOD_TICKS - 1;
    __asm__ volatile("dsb sy");
    puts_("; now full, duty "); hex(REG(FAN_PWM_PA + FAN_PWM_DUTY)); put('\n');
}
#endif

/* The page that stands in for a PL031: ApplePL031RTC reads the time from +0 when it starts. */
static void set_clock(uint64_t fdt, uint64_t start, uint64_t freq) {
    uint64_t now, time = 0;
    const uint8_t *p = command_line(fdt, "macos.time=");
    for (; p && *p >= '0' && *p <= '9' && time < 1ULL << 32; ++p) time = time * 10 + (*p - '0');
    puts_(time ? "[loader] time from the command line: " : "[loader] time of the build: ");
    if (!time) time = payload.time;
    __asm__ volatile("isb\n mrs %0, cntvct_el0" : "=r"(now));
    time += (now - start) / freq;
    hex(time); put('\n');
    clean_invalidate(RTC_PA, RTC_SIZE);
    for (uint64_t i = 0; i < RTC_SIZE; i += 8) *(volatile uint64_t *)(RTC_PA + i) = 0;
    *(volatile uint32_t *)RTC_PA = (uint32_t)time;
}

#ifdef DISP_PA
/* Command engine threads of Linux's display driver may still run and write display registers. */
static void stop_gce(void) {
    for (uint64_t t = 0; t < 24; ++t) {
        const uint64_t thread = GCE_PA + 0x100 + t * 0x80;
        if (!(REG(thread + 0x04) & 1) && !REG(thread + 0x10)) continue;
        REG(thread + 0x14) = 0;                     /* interrupts off, then warm reset, then disable */
        REG(thread + 0x00) = 1;
        for (uint32_t n = 0; n < 100000 && REG(thread + 0x00) & 1; ++n) {}
        REG(thread + 0x04) = 0;
        REG(thread + 0x10) = 0;
        puts_(" gce thread "); hex(t);
    }
    __asm__ volatile("dsb sy");
}

/* How many frames RDMA0 finishes in 100 ms, which is 6 when the panel's 60 Hz stream runs. */
static uint32_t count_frames(uint64_t freq) {
    uint64_t start, now;
    uint32_t frames = 0;
    __asm__ volatile("isb\n mrs %0, cntvct_el0" : "=r"(start));
    REG(DISP_PA + 0x3004) = 0;
    do {
        if (REG(DISP_PA + 0x3004) & 4) { ++frames; REG(DISP_PA + 0x3004) = 0; }
        __asm__ volatile("isb\n mrs %0, cntvct_el0" : "=r"(now));
    } while (now - start < freq / 10);
    return frames;
}

/* Linux left its display running (its driver's shutdown must have been skipped): one plane on layer 0 of OVL0_2L, a
 * cursor on layer 3 of OVL0. Point the plane at our buffer. Returns 0 if this is not what is there. */
static int take_over_display(uint64_t freq) {
    const uint32_t size = REG(DISP_PA + 0x1038);
    puts_("[loader] display: ovl "); hex(REG(DISP_PA + 0x100c)); puts_(" layers "); hex(REG(DISP_PA + 0x102c));
    puts_(" con "); hex(REG(DISP_PA + 0x1030)); puts_(" size "); hex(size); puts_(" pitch "); hex(REG(DISP_PA + 0x1044));
    puts_(" address "); hex(REG(DISP_PA + 0x1f40)); puts_(" backlight "); hex(REG(PWM_PA)); put(' ');
    hex(REG(PWM_PA + 0x1c)); puts_(" frames in 100 ms "); hex(count_frames(freq)); put('\n');
    if (!(REG(DISP_PA + 0x100c) & 1) || !(REG(DISP_PA + 0x102c) & 1) || size != (PANEL_HEIGHT << 16 | PANEL_WIDTH) ||
        (REG(DISP_PA + 0x1030) & 0xf000) != 0x2000)
        return 0;
    puts_("[loader] display:");
    stop_gce();
    REG(DISP_PA + 0x002c) &= ~8u;                   /* no cursor */
    REG(DISP_PA + 0x1044) = PANEL_PITCH;
    REG(DISP_PA + 0x1f40) = PANEL_PA;
    __asm__ volatile("dsb sy");
    const uint32_t frames = count_frames(freq);
    puts_(" now address "); hex(REG(DISP_PA + 0x1f40)); puts_(" frames in 100 ms "); hex(frames); put('\n');
    return frames != 0;
}
#endif

/* A landscape picture that shows which way is up: white frame, an arrow pointing up, and a square in each corner: red
 * top left, green top right, blue bottom left, yellow bottom right. */
static void draw_pattern(void) {
    for (uint32_t y = 0; y < PICTURE_HEIGHT; ++y) {
        volatile uint32_t *const row = (volatile uint32_t *)(payload.picture + (uint64_t)y * PICTURE_PITCH);
        for (uint32_t x = 0; x < PICTURE_WIDTH; ++x) {
            const uint32_t right = PICTURE_WIDTH - 1 - x, bottom = PICTURE_HEIGHT - 1 - y;
            const uint32_t off_center = x < PICTURE_WIDTH / 2 ? PICTURE_WIDTH / 2 - x : x - PICTURE_WIDTH / 2;
            uint32_t color = 0x202020;
            if (x < 6 || y < 6 || right < 6 || bottom < 6) color = 0xffffff;
            else if (x < 120 && y < 120) color = 0xff0000;
            else if (right < 120 && y < 120) color = 0x00ff00;
            else if (x < 120 && bottom < 120) color = 0x0000ff;
            else if (right < 120 && bottom < 120) color = 0xffff00;
            else if (y >= 150 && y < 350 ? off_center < y - 150 : y >= 350 && y < 600 && off_center < 60) color = 0xffffff;
            row[x] = 0xff000000 | color;
        }
    }
    __asm__ volatile("dsb sy");
}

/* Boot_Video in boot_args: address, display (0: text), bytes per row, width, height, depth. Checked in the kernel's
 * PE_init_platform, 0xfffffe000a83bbec. The kernel maps the buffer as device memory (GRE) and clears it with 16-byte
 * stores, so a row must be a multiple of 16 bytes. */
static void set_up_screen(uint64_t freq) {
    if (payload.screen == SCREEN_OFF) return;
    clean_invalidate(PANEL_PA, PANEL_SIZE);
    clean_invalidate(payload.picture, PICTURE_SIZE);
    draw_pattern();
    const struct rotation r = { (const void *)payload.picture, (void *)PANEL_PA, PICTURE_PITCH, PANEL_PITCH,
                                PICTURE_WIDTH, PICTURE_HEIGHT };
    uint64_t start, end;
    __asm__ volatile("isb\n mrs %0, cntvct_el0" : "=r"(start));
    rotate_rect(&r, 0, 0, PICTURE_WIDTH, PICTURE_HEIGHT);
    __asm__ volatile("dsb sy\n isb\n mrs %0, cntvct_el0" : "=r"(end));
    clean_invalidate(payload.picture, PICTURE_SIZE);
    puts_("[loader] picture at "); hex(payload.picture); puts_(", copied to the panel in ");
    hex((end - start) * 1000000 / freq); puts_(" us without caches\n");
#ifdef DISP_PA
    if (!take_over_display(freq)) { puts_("[loader] no usable display\n"); return; }
    FIELD(RL_DISP_PA) = DISP_PA;
#endif
    if (payload.screen == SCREEN_PATTERN) return;
    const int turned = payload.screen == SCREEN_CONSOLE;
    if (turned) {
        FIELD(RL_PANEL_PA) = PANEL_PA;
        FIELD(RL_PICTURE_PA) = payload.picture;
        FIELD(RL_PICTURE_VA) = payload.picture_va;
    }
    const uint64_t video[6] = {
        turned ? payload.picture : PANEL_PA, 0, turned ? PICTURE_PITCH : PANEL_PITCH,
        turned ? PICTURE_WIDTH : PANEL_WIDTH, turned ? PICTURE_HEIGHT : PANEL_HEIGHT, 32,
    };
    for (uint32_t i = 0; i < 6; ++i) ((volatile uint64_t *)(payload.boot_args + 0x28))[i] = video[i];
    __asm__ volatile("dsb sy");
}

#ifdef CONNSYS_STATE
/* Is the Wi-Fi and Bluetooth subsystem still powered after kexec? Only looks, and never at the subsystem itself: an
 * access to it hangs the bus when it is off. Each address is in the log before it is read, so a hang names it.
 * SPM and infracfg_ao are always on. The last one, in infracfg, has no clock gate that Linux knows, and Linux's driver
 * reads it while the subsystem is off; it has not been read after a kexec before. */
static void show_connsys(void) {
    static const uint64_t at[] = { 0x10001724, 0x10001228, 0x1000616c, 0x10006504, 0x1020e504 };
    puts_("[loader] connsys power:");
    for (uint32_t i = 0; i < sizeof at / sizeof *at; ++i) {
        put(' '); hex(at[i]); put('='); hex(REG(at[i]));
    }
    puts_(" done\n");
}
#endif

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
#ifdef FAN
    start_fan();
#endif
    if (payload.magic != LOG_MAGIC || payload.count > 8) stop("no payload table");
#ifdef XHCI_PA
    halt_usb(freq);
#endif
    const uint64_t end = base + IMAGE_SIZE;
    for (uint64_t i = 0; i < payload.count; ++i) {
        const struct part *p = &payload.part[i];
        if (p->dest < end && base < p->dest + p->size) stop("the image overlaps its destination");
    }
    if (payload.picture < end && base < payload.picture + PICTURE_SIZE) stop("the image overlaps the picture");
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
    set_up_cores(fdt, &payload.cores, freq);
#ifdef TRACE_PA
    start_monitor();
#endif
    set_up_screen(freq);
    set_clock(fdt, start, freq);
    pass_thermal(fdt);
    /* The kernel restarts the watchdog (cave.S) until the run would exceed its limit. */
    if (payload.run_s > WDT_S) {
        FIELD(RL_START) = start;
        FIELD(RL_HZ) = freq;
        FIELD(RL_LAST) = start + (payload.run_s - WDT_S) * freq;
        FIELD(RL_TEST) = payload.test;
        FIELD(RL_TEST_AT) = start + payload.test_s * freq;
        FIELD(RL_WDT_PA) = WDT_PA;
    }
#ifdef CONNSYS_STATE
    show_connsys();
#endif
    puts_("[loader] run limit "); hex(payload.run_s); puts_(" s\n");
    puts_("[loader] kernel entry "); hex(payload.entry); puts_(" boot_args "); hex(payload.boot_args); put('\n');
    wdt(0x08, 0x1971);
    enter_kernel(payload.entry, payload.boot_args);
}
