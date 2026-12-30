/* SPDX-License-Identifier: MIT
 *
 * The first stage: started by the bootloader in front of Linux's kernel in the same boot image, it starts macOS from the
 * card (store.h) or goes on with that Linux as if it had never been there. Linux is the answer to every problem: no card, a
 * damaged table, state or image, a processor exception, and a first stage that did not come to an end the last time.
 * The watchdog runs all the time.
 *
 * QEMU build: the card is a piece of RAM, and so are the watchdog and the pages that keep their contents over a reset.
 *
 * The watchdog's registers: Linux's drivers/watchdog/mtk_wdt.c (GPL-2.0-or-later). No code taken. */
#include <arm_neon.h>
#include <stdint.h>

static void sha256_fast(uint32_t h[8], const uint8_t *p);
#define SHA256_BLOCK sha256_fast
#include "bare.h"
#include "font.h"
#include "store.h"

#ifdef QEMU
#define RAM_PA 0x7f000000UL
#define WDT_PA RAM_PA
#define MACOS_LOG_PA (RAM_PA + 0x1000)
#define KEY_PA (RAM_PA + 0x2000)
#define NOTE_PA (RAM_PA + 0x4000)
#define DISK_PA 0x50000000UL
#define IMAGE_PA 0x60000000UL
#else
#define WDT_PA 0x10007000UL
#define NOTE_PA 0x2000fc000UL /* free: the last 16 KiB of the megabyte that Linux keeps for logs */
#define MACOS_LOG_PA 0x2000e0000UL
#define IMAGE_PA 0x80000000UL   /* free to 0x9fb00000 */
#define LK_TREE_PA 0x47c80000UL /* the device tree as the bootloader hands it over */
#define LK_SCREEN_PA 0x7e3b0000UL
#define LK_OVERLAY_PA 0x7e7a0000UL /* its second picture lies on top */
#endif
#ifdef QEMU
#define TREE_MAX 0x1ff000u /* QEMU's own tree has a megabyte */
#else
#define TREE_MAX 0x7f000u
#endif
#define NOTE_SIZE 0x4000u
#define NOTE_MAGIC 0x4547415453383654ULL /* "T68STAGE" */
#define NOTE_RUNS 0x534e5552454741ULL    /* "AGERUNS" */
#define NOTE_TEXT 0x20
#define REG32(at) (*(volatile uint32_t *)(at))
#define REG64(at) (*(volatile uint64_t *)(at))

struct config {
    uint64_t magic, linux_back, linux_first, reserved;
}; /* filled in by pack_stage1.py */
__attribute__((used, section(".data"))) volatile struct config config = {0x31454741545334ULL, 0, 0, 0};

extern char _start[] __attribute__((visibility("hidden")));
extern char __size[] __attribute__((visibility("hidden")));
void leave(uint64_t entry, uint64_t tree) __attribute__((noreturn, visibility("hidden")));

static uint64_t tree;
static uint32_t wdt_mode, wdt_length;
#ifndef QEMU
static int screen;
#endif

void *memset(void *to, int v, unsigned long n) {
    for (volatile uint8_t *p = to; n--;)
        *p++ = (uint8_t)v;
    return to;
}
void *memcpy(void *to, const void *from, unsigned long n) {
    volatile uint8_t *p = to;
    for (const uint8_t *q = from; n--;)
        *p++ = *q++;
    return to;
}

uint64_t now_us(void) {
    uint64_t t, hz;
    __asm__ volatile("isb\n mrs %0, cntvct_el0\n mrs %1, cntfrq_el0" : "=r"(t), "=r"(hz));
    return t / hz * 1000000 + t % hz * 1000000 / hz;
}

/* ---- SHA-256 with the processor's instructions: only the 64 bytes themselves are read from memory */
static void sha256_fast(uint32_t h[8], const uint8_t *p) {
    static const uint32_t rounds[64] __attribute__((aligned(16))) = {
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
        0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
        0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
        0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
        0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
        0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
        0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
        0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
    uint32x4_t a = vld1q_u32(h), e = vld1q_u32(h + 4), w[4];
    const uint32x4_t a0 = a, e0 = e;
    for (uint32_t i = 0; i < 4; ++i)
        w[i] = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(p + 16 * i)));
    for (uint32_t i = 0; i < 16; ++i) {
        const uint32x4_t now = w[i & 3], add = vaddq_u32(now, vld1q_u32(rounds + 4 * i)), before = a;
        a = vsha256hq_u32(a, e, add);
        e = vsha256h2q_u32(e, before, add);
        if (i < 12)
            w[i & 3] = vsha256su1q_u32(vsha256su0q_u32(now, w[(i + 1) & 3]), w[(i + 2) & 3], w[(i + 3) & 3]);
    }
    vst1q_u32(h, vaddq_u32(a, a0));
    vst1q_u32(h + 4, vaddq_u32(e, e0));
}

/* ---- text: to the page that Linux can read later, and to the bootloader's picture, turned by 90 degrees */
#ifndef QEMU
static void draw(char c) {
    enum {
        SCALE = 2,
        WIDTH = 6 * SCALE,
        HEIGHT = 10 * SCALE,
        COLUMNS = 1334 / WIDTH - 2,
        ROWS = 750 / HEIGHT - 2
    };
    static uint32_t column, row;
    if (c == '\n' || column == COLUMNS) {
        column = 0;
        row = row + 1 == ROWS ? 0 : row + 1;
        if (c == '\n') return;
    }
    const uint8_t *const g = font[c >= ' ' && c <= '~' ? c - ' ' : 0];
    for (uint32_t x = 0; x < WIDTH; ++x)
        for (uint32_t y = 0; y < HEIGHT; ++y) {
            const uint32_t gx = x / SCALE, gy = y / SCALE;
            const uint32_t on = gx < 5 && gy < 7 && g[gx] >> gy & 1;
            const uint64_t panel_row = (column + 1) * WIDTH + x,
                           panel_column = 749 - ((row + 1) * HEIGHT + y);
            REG32(LK_SCREEN_PA + panel_row * 3072 + panel_column * 4) = on ? 0xffffffffu : 0xff000000u;
        }
    ++column;
}
static void clear_screen(void) {
    for (uint64_t i = 0; i < 3072 * 1334; i += 8)
        REG64(LK_SCREEN_PA + i) = 0xff000000ff000000ULL;
    for (uint64_t i = 0; i < 3000 * 1334; i += 8)
        REG64(LK_OVERLAY_PA + i) = 0;
}
#endif
void put(char c) {
    const uint64_t n = REG64(NOTE_PA + 16);
    if (n < NOTE_SIZE - NOTE_TEXT) {
        *(volatile char *)(NOTE_PA + NOTE_TEXT + n) = c;
        REG64(NOTE_PA + 16) = n + 1;
    }
#ifdef QEMU
    REG32(0x09000000) = (uint8_t)c;
#else
    if (screen) draw(c);
#endif
}
static void puts_(const char *s) {
    while (*s)
        put(*s++);
}
static void hex(uint64_t v) {
    int shift = 60;
    while (shift && !(v >> shift))
        shift -= 4;
    puts_("0x");
    for (; shift >= 0; shift -= 4)
        put("0123456789abcdef"[(v >> shift) & 15]);
}

/* ---- the watchdog */
static void wdt(uint32_t reg, uint32_t v) {
    REG32(WDT_PA + reg) = v;
    __asm__ volatile("dsb sy");
}
static void kick(void) {
    wdt(0x08, 0x1971);
}

/* ---- the ways out */
static void clean(uint64_t at,
                  uint64_t size) { /* old lines of a cache must not hide what was written without it */
    for (uint64_t p = at & ~63ULL; p < at + size; p += 64)
        __asm__ volatile("dc civac, %0" ::"r"(p));
    __asm__ volatile("dsb sy");
}
static __attribute__((noreturn)) void go_to_linux(const char *why) {
    const uint64_t entry = (uint64_t)_start - config.linux_back;
    puts_(why);
    puts_(". Linux starts\n");
#ifndef QEMU
    card_stop();
#endif
    REG32(entry) = (uint32_t)config.linux_first; /* its first instruction, which led here */
    clean(entry, 4);
    wdt(0x04, (wdt_length & 0xffe0) | 8); /* the watchdog as the bootloader left it, from the start again */
    kick();
    wdt(0x00, 0x22000000 | (wdt_mode & 0xff));
    REG64(NOTE_PA + 8) = 0;
    __asm__ volatile("dsb sy");
    leave(entry, tree);
}

/* Any exception. The stack is empty again, or as it was when the attempt began that ended here. */
extern uint64_t attempt_sp __attribute__((visibility("hidden")));
void give_up(uint64_t sp) __attribute__((noreturn, visibility("hidden")));
void stage1_fault(uint64_t esr, uint64_t elr, uint64_t far) {
    static int again;
    const uint64_t back = attempt_sp;
    attempt_sp = 0; /* an exception in here is not part of it */
    if (!back) {
        if (again)
            for (;;)
                __asm__ volatile("wfe"); /* the watchdog ends it, and the next start is Linux */
        again = 1;
    }
    puts_("\nexception ");
    hex(esr);
    puts_(" at ");
    hex(elr - (uint64_t)_start);
    puts_(" address ");
    hex(far);
    put('\n');
    if (back && esr >> 26 == 0x25) { /* a data abort */
        puts_("the rest of this is left out\n");
        give_up(back);
    }
    go_to_linux("the first stage failed");
}

/* ---- the card */
#ifdef QEMU
static int read_disk(void *context, uint64_t sector, uint32_t count, void *to) {
    (void)context;
    if (sector + count > QEMU_SECTORS) return 1;
    for (uint64_t i = 0; i < count * 64ULL; ++i)
        ((uint64_t *)to)[i] = ((const uint64_t *)(DISK_PA + sector * 512))[i];
    return 0;
}
static int write_state(uint64_t first, uint32_t at, const void *sector) {
    for (uint32_t i = 0; i < 64; ++i)
        REG64(DISK_PA + (first + at) * 512 + i * 8) = ((const uint64_t *)sector)[i];
    return 0;
}
static uint64_t start_disk(void) {
    return QEMU_SECTORS;
}
static int key_down(void) {
    return REG32(KEY_PA) == 1;
}
static uint64_t clock_now(void) {
    return 1798300000;
}
#else
#define read_disk card_read
#define write_state card_write_state
#define start_disk card_start
#define key_down vol_down
#define clock_now clock_chip
#endif

/* Adds words to the end of the device tree, where the loader finds them: it looks through all of its bytes. */
static uint64_t words_at;
static int add_words(const char *s) {
    for (; *s; ++s) {
        if (words_at >= TREE_MAX) return 1;
        *(volatile char *)(tree + words_at++) = *s;
    }
    return 0;
}
static int tell_loader(uint64_t time, const char *args) {
    char digits[21];
    uint32_t i = sizeof digits - 1;
    const int time_known = time != 0;
    digits[i] = 0;
    do
        digits[--i] = (char)('0' + time % 10);
    while (time /= 10);
    if (tree & 7 || REG32(tree) != 0xedfe0dd0) return 1;
    words_at = __builtin_bswap32(REG32(tree + 4));
    if (words_at < 0x200 || words_at > TREE_MAX) return 1;
    *(volatile char *)(tree + words_at++) = 0;
    if ((time_known && (add_words("macos.time=") || add_words(digits + i))) || add_words(" ") ||
        add_words(args))
        return 1;
    do
        *(volatile char *)(tree + words_at++) = 0;
    while (words_at & 7 || words_at < 8);
    if (words_at > TREE_MAX) return 1;
    REG32(tree + 4) = __builtin_bswap32((uint32_t)words_at);
    clean(tree, words_at);
    return 0;
}

static const char *load(const struct disk *d, uint64_t at, const struct store_header *h) {
    uint8_t *const to = (uint8_t *)IMAGE_PA;
    struct sha256 s;
    uint8_t sum[32];
    const uint64_t start = now_us(), room = (h->bytes + 511) & ~511ULL;
    if ((uint64_t)_start + (uint64_t)(__size - _start) > IMAGE_PA &&
        (uint64_t)_start - config.linux_back < IMAGE_PA + room)
        return "the first stage is in the way";
    clean(IMAGE_PA, room);
    sha256_start(&s);
    for (uint64_t done = 0; done < h->bytes;) {
        const uint64_t left = h->bytes - done, n = left < 1 << 20 ? left : 1 << 20;
        kick();
        if (d->read(d->context, at + done / 512, (uint32_t)((n + 511) / 512), to + done))
            return "the image cannot be read";
        sha256_add(&s, to + done, n);
        done += n;
    }
    sha256_end(&s, sum);
    if (!store_same(sum, h->sha256, 32)) return "the image is damaged";
    if (!is_image(to)) return "this is not a kernel image";
    hex(h->bytes);
    puts_(" bytes, checked, after ");
    hex((now_us() - start) / 1000);
    puts_(" ms\n");
    return 0;
}

void stage1_main(uint64_t base, uint64_t fdt) {
    static uint8_t sector[512] __attribute__((aligned(64)));
    static struct store_state states[2] __attribute__((aligned(64))), state __attribute__((aligned(64)));
    static struct store_header header[2] __attribute__((aligned(64)));
    tree = fdt;
    wdt_mode = REG32(WDT_PA);
    wdt_length = REG32(WDT_PA + 4);
    wdt(0x04, (31 * 64) << 5 | 8);
    kick();
    wdt(0x00, 0x22000035);
    clean(NOTE_PA, NOTE_SIZE);
    const int died =
        bits_set(REG64(NOTE_PA) ^ NOTE_MAGIC) <= 4 && bits_set(REG64(NOTE_PA + 8) ^ NOTE_RUNS) <= 4;
    if (!died ||
        REG64(NOTE_PA + 16) > NOTE_SIZE - NOTE_TEXT) /* else go on behind the text of the start that hung */
        for (uint32_t i = 0; i < NOTE_SIZE; i += 8)
            REG64(NOTE_PA + i) = 0;
    REG64(NOTE_PA) = NOTE_MAGIC;
    REG64(NOTE_PA + 8) = NOTE_RUNS;
    puts_("[stage1] at ");
    hex(base);
    puts_(" tree ");
    hex(fdt);
    puts_(" watchdog ");
    hex(wdt_mode);
    put(' ');
    hex(wdt_length);
    put('\n');
    if (died) go_to_linux("the first stage did not come to an end the last time");
#ifndef QEMU
    if (fdt == LK_TREE_PA) {
        clear_screen();
        screen = 1;
    } /* started by anything else, the display may be off */
#endif

#ifdef RECORD
    if (fdt != LK_TREE_PA) go_to_linux("not started by the bootloader, nothing recorded");
    record();
    go_to_linux("recorded");
#endif
#ifdef QEMU
    if (REG32(KEY_PA) == 2) __asm__ volatile("udf #0"); /* a deliberate crash */
#endif
    const char *why = "no card";
    uint64_t first = 0, sectors = 0;
    uint32_t slot[2];
    const struct disk d = {read_disk, 0, start_disk()};
    if (!d.sectors) go_to_linux(why);
    if ((why = find_partition(&d, STORE_GUID, sector, &first, &sectors))) go_to_linux(why);
    const uint32_t images = read_headers(&d, first, sectors, header, slot);
    if (!images) go_to_linux("no image");
    if (d.read(0, first + STORE_STATE_AT(0), 1, &states[0]) ||
        d.read(0, first + STORE_STATE_AT(1), 1, &states[1]))
        go_to_linux("the state cannot be read");
    const int copy = newest_state(states);
    if (copy >= 0)
        state = states[copy];
    else
        first_state(&state);

    clean(MACOS_LOG_PA, RL_TEXT);
    const int last = how_it_ended(REG64(MACOS_LOG_PA + RL_MAGIC), REG64(MACOS_LOG_PA + RL_END));
    int choice = choose(&state, last, &why);
    puts_(choice == STORE_MACOS ? "\nmacOS starts now (" : "\nLinux starts now (");
    puts_(why);
    puts_(choice == STORE_MACOS ? "). Hold Vol-Down for Linux.\n" : "). Hold Vol-Down for macOS.\n");
    const uint64_t end = now_us() + state.wait_s * 1000000ULL;
    int key;
    while (!(key = key_down()) && now_us() < end)
        kick();
    if (key) {
        puts_("Vol-Down\n");
        choice = choice == STORE_MACOS ? STORE_LINUX : STORE_MACOS;
    }

    const int changed = next_state(&state, last, choice), to = copy == 0;
    seal_state(&state);
    if (choice != STORE_MACOS) {
        if (changed && write_state(first, STORE_STATE_AT(to), &state)) puts_("the state was not written\n");
        go_to_linux("chosen");
    }
    for (uint32_t i = 0; i < images; ++i) {
        const struct store_header *const h = &header[slot[i]];
        puts_(h->name);
        puts_(": ");
        if ((why = load(&d, first + slot_at(sectors, slot[i]), h))) {
            puts_(why);
            put('\n');
            continue;
        }
        if (write_state(first, STORE_STATE_AT(to), &state) ||
            d.read(0, first + STORE_STATE_AT(to), 1, sector) || !store_same(sector, &state, sizeof state))
            go_to_linux("the state was not written");
        if (tell_loader(clock_now(), h->args)) go_to_linux("no room for the loader's words");
#ifndef QEMU
        card_stop();
#endif
        clean(IMAGE_PA, h->bytes);
        kick();
        REG64(NOTE_PA + 8) = 0;
        puts_("macOS starts\n");
        __asm__ volatile("dsb sy");
        leave(IMAGE_PA, tree);
    }
    go_to_linux("no usable image");
}
