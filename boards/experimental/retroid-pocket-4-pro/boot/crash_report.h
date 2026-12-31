/* SPDX-License-Identifier: MIT
 *
 * What is left of a run of macOS that did not end well: why, and the last lines of its console.
 *
 * The RAM console (ramlog.h) survives a reset, but the loader clears it for the next run. So the loader calls cr_take()
 * first, which keeps the reason and the last lines in a page of their own. In macOS, mt6893_report.cpp then writes them to a
 * file. If Linux starts next, crash_report.py reads either of the two. It has its own copy of these rules, and
 * tests/test_mt6893_report.py compares both.
 *
 * Only lines that begin with a known word are kept, and none of the radios' or the keyboard's: the console also has lines of
 * Apple's drivers and of programs, with names of networks and devices. cr_clean() then removes addresses of radios.
 *
 * Runs in the loader with the MMU off: no atomics, no unaligned access, no library. Values may have some wrong bits. */
#ifndef MT6893_CRASH_REPORT_H
#define MT6893_CRASH_REPORT_H
#include <stdint.h>
#include "ramlog.h"

#define CR_PA 0x2000f8000UL /* 16 KiB between the trace ring's copy and the first stage's note */
#define CR_SIZE 0x4000u
/* Byte offsets of 64-bit fields */
#define CR_MAGIC 0x00
#define CR_STATE 0x08 /* CR_NEW ... */
#define CR_COUNT 0x10 /* bytes of text in all; the newest CR_TEXT_SIZE are there, as a ring */
#define CR_CAUSE 0x18 /* CR_PANIC ... */
#define CR_ALIVE 0x20 /* seconds from the loader's start to the last sign of life */
#define CR_LOST 0x28  /* reports before this one that nobody has saved */
#define CR_REASON 0x40
#define CR_REASON_SIZE 0xc0u
/* The run that goes on now. */
#define CR_LIMIT                                                                                             \
    0x100 /* RL_LAST as the loader sets it: where the run limit ends the restarts of the watchdog */
#define CR_FREEZE 0x108   /* CR_FROZEN + why (mt6893_unfreeze_policy.hpp): the desktop has stood still */
#define CR_RESTARTS 0x110 /* how often it has restarted the Mac in a row */
#define CR_ROWS 0x118     /* CORE_ROWS (cores.h): the first stage clears the cores' page after a reset, but not this one */
#define CR_TEXT 0x200
#define CR_TEXT_SIZE (CR_SIZE - CR_TEXT)
#define CR_LINE 256u

#define CR_MAGIC_VALUE 0x5450523339383654ULL /* "T6893RPT" */
#define CR_LOG_MAGIC 0x474f4c3339383654ULL   /* loader.c LOG_MAGIC */
#define CR_FROZEN 0x4e455a4f52460000ULL      /* "\0\0FROZEN" */

enum { CR_NONE, CR_NEW, CR_SAVING, CR_SAVED, CR_HELD }; /* held: a run ended badly while it was saving one */
enum { CR_GOOD, CR_PANIC, CR_POWER, CR_FREEZE_END, CR_EARLY, CR_RUN_LIMIT, CR_NO_WATCH, CR_HANG, CR_CAUSES };

/* Lists of words, each with a zero behind it and an empty one at the end. No tables of pointers: nobody relocates the loader. */
static inline const char *cr_causes(void) {
    return "\0"
           "kernel panic\0"
           "the safety layer switched the power off\0"
           "the desktop stood still, although the kernel went on\0"
           "reset before the kernel had set up its watchdog\0"
           "reset at the run limit; macOS was still running\0"
           "reset by the watchdog: the thread that watches the temperatures had stopped\0"
           "reset while macOS was running: a hang that the watchdog ended, or somebody held the power "
           "button\0";
}

/* A line of the console is kept if it starts with one of these, one of cr_in_panic only behind a panic's first line. */
static inline const char *cr_lines(void) {
    return "[loader] \0"
           "[EL1-SHIM] \0"
           "[UFS] \0"
           "[MALUM-NVRAM] \0"
           "[MALUM-LOAD] \0"
           "[MT6893-AUDIO] \0"
           "[MT6893-AWAKE] \0"
           "[MT6893-CHARGE] \0"
           "[MT6893-CLOCK24] \0"
           "[MT6893-CORES] \0"
           "[MT6893-CPU] \0"
           "[MT6893-DISP] \0"
           "[MT6893-GPU] \0"
           "[MT6893-I2C] \0"
           "[MT6893-KEXT] \0"
           "[MT6893-LIGHT] \0"
           "[MT6893-RAM] \0"
           "[MT6893-REPORT] \0"
           "[MT6893-SAFETY] \0"
           "[MT6893-SD] \0"
           "[MT6893-STOP] \0"
           "[MT6893-UNFREEZE] \0"
           "[MT6893-USB] \0"
           "memorystatus: \0";
}
static inline const char *cr_in_panic(void) {
    return "Debugger message:\0"
           "OS release type:\0"
           "OS version:\0"
           "Kernel version:\0"
           "Kernel slide:\0"
           "Kernel text\0"
           "KernelCache \0"
           "mach_absolute_time:\0"
           "Epoch Time:\0"
           "Boot    :\0"
           "Calendar:\0"
           "TPIDR\0"
           "CORE \0"
           "Compressor Info:\0"
           "Panicked task\0"
           "Panicked thread:\0"
           "lr: \0"
           "Kernel Extensions in backtrace:\0"
           "com.apple.\0"
           "dependency:\0"
           "last started kext\0"
           "x0:\0"
           "x1:\0"
           "x2:\0"
           "x3:\0"
           "x4:\0"
           "x5:\0"
           "x6:\0"
           "x7:\0"
           "x8:\0"
           "x9:\0"
           "x10:\0"
           "x11:\0"
           "x12:\0"
           "x13:\0"
           "x14:\0"
           "x15:\0"
           "x16:\0"
           "x17:\0"
           "x18:\0"
           "x19:\0"
           "x20:\0"
           "x21:\0"
           "x22:\0"
           "x23:\0"
           "x24:\0"
           "x25:\0"
           "x26:\0"
           "x27:\0"
           "x28:\0"
           "fp:\0"
           "sp:\0"
           "pc:\0"
           "cpsr:\0"
           "esr:\0"
           "far:\0";
}
/* From one of these words on, a line is cut. In small letters. */
static inline const char *cr_private(void) {
    return "ssid\0"
           "psk\0"
           "passw\0"
           "passphrase\0"
           "secret\0"
           "token\0"
           "key=\0"
           "key:\0";
}
#define CR_PANIC_LINE "panic(cpu "
#define CR_POWER_LINE "[MT6893-STOP] POWER OFF: "
#define CR_CUT_LINE "[MT6893-STOP] CUTTING THE POWER NOW: "
#define CR_FREEZE_LINE "[MT6893-UNFREEZE] STANDS STILL: "

typedef volatile uint8_t *cr_bytes;
static inline uint64_t cr_get(cr_bytes p, uint32_t at) {
    return *(volatile uint64_t *)(p + at);
}
static inline void cr_set(cr_bytes p, uint32_t at, uint64_t v) {
    *(volatile uint64_t *)(p + at) = v;
}
/* A reset may flip a few bits. */
static inline int cr_like(uint64_t a, uint64_t b) {
    uint32_t n = 0;
    for (uint64_t v = a ^ b; v; v &= v - 1)
        ++n;
    return n <= 4;
}

static inline char cr_small(char c) {
    return c >= 'A' && c <= 'Z' ? (char)(c + 32) : c;
}
static inline int cr_hex(char c) {
    c = cr_small(c);
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
}
static inline int cr_starts(const char *line, const char *word) {
    while (*word)
        if (*line++ != *word++) return 0;
    return 1;
}
static inline const char *cr_after(const char *word) {
    while (*word++) {
    }
    return word;
}
static inline int cr_starts_any(const char *line, const char *words) {
    for (; *words; words = cr_after(words))
        if (cr_starts(line, words)) return 1;
    return 0;
}
static inline const char *cr_cause(uint64_t cause) {
    const char *text = cr_causes();
    if (cause >= CR_CAUSES) return "?";
    while (cause--)
        text = cr_after(text);
    return text;
}

/* Takes out what must not be in a report: six pairs of hexadecimal digits are the address of a radio. */
static inline void cr_clean(char *line) {
    for (char *p = line; *p; ++p) {
        if (*p == '\t') *p = ' ';
        if (*p < ' ' || *p > '~') *p = '?';
        uint32_t n = 0;
        while (n < 17 && (n % 3 == 2 ? p[n] == ':' || p[n] == '-' : cr_hex(p[n])))
            ++n;
        if (n == 17)
            for (uint32_t i = 0; i < 17; ++i)
                if (i % 3 != 2) p[i] = '*';
    }
    for (char *p = line; *p; ++p)
        for (const char *word = cr_private(); *word; word = cr_after(word)) {
            uint32_t n = 0;
            while (word[n] && cr_small(p[n]) == word[n])
                ++n;
            if (!word[n]) {
                *p = 0;
                return;
            }
        }
}

struct cr_reader { /* the console's text in order, although its end is a ring */
    cr_bytes log;
    uint64_t at, count, size;
    int torn; /* the end of the line where the ring begins has been told */
};
static inline struct cr_reader cr_open(cr_bytes log, uint64_t room) {
    struct cr_reader r = {log, 0, cr_get(log, RL_COUNT), room, 0};
    if (r.count > 1ULL << 40) r.count = room; /* wrong bits */
    return r;
}
static inline int cr_next(struct cr_reader *r) { /* -1: the end */
    if (r->at >= r->count) return -1;
    uint64_t at = r->at;
    if (r->count > r->size && at >= r->size - RL_TAIL) {
        /* The ring starts behind the newest byte. Two halves of lines meet here: they must not look like one. */
        const uint64_t head = r->size - RL_TAIL, n = at - head;
        if (n >= RL_TAIL) return -1;
        if (!r->torn) return r->torn = 1, '\n';
        at = head + (r->count - r->size + n) % RL_TAIL;
    }
    ++r->at;
    return r->log[RL_TEXT + at];
}
/* A line without its end, cut at CR_LINE. 0 at the end of the text. */
static inline int cr_line(struct cr_reader *r, char *line) {
    uint32_t n = 0;
    int c = cr_next(r);
    if (c < 0) return 0;
    for (; c >= 0 && c != '\n'; c = cr_next(r))
        if (c != '\r' && c && n < CR_LINE - 1) line[n++] = (char)c;
    line[n] = 0;
    return 1;
}

static inline void cr_reason(cr_bytes page, const char *text) {
    uint32_t n = 0;
    for (; text[n] && n < CR_REASON_SIZE - 1; ++n)
        page[CR_REASON + n] = (uint8_t)text[n];
    for (; n < CR_REASON_SIZE; ++n)
        page[CR_REASON + n] = 0;
}

/* The lines of the log that may be kept, into the page's text; the reason, if one of them has it. Returns CR_PANIC,
 * CR_POWER, CR_FREEZE_END, or CR_GOOD for none of these. */
static inline uint32_t cr_copy(cr_bytes log, uint64_t room, cr_bytes page) {
    char line[CR_LINE];
    struct cr_reader r = cr_open(log, room);
    uint32_t cause = CR_GOOD;
    uint64_t count = 0;
    while (cr_line(&r, line)) {
        char *text = line, *why = 0;
        uint32_t found = CR_GOOD;
        for (char *p = line; *p && !why; ++p) /* the first line may come behind an unfinished one */
            if (cr_starts(p, CR_PANIC_LINE)) why = text = p, found = CR_PANIC;
        if (cr_starts(line, CR_POWER_LINE) || cr_starts(line, CR_CUT_LINE)) why = line + 14, found = CR_POWER;
        if (cr_starts(line, CR_FREEZE_LINE)) why = line + 18, found = CR_FREEZE_END;
        if (!why && !cr_starts_any(line, cr_lines())) {
            if (cause != CR_PANIC) continue;
            const char *p = line;
            while (*p == ' ' || *p == '\t')
                ++p;
            if (!cr_starts_any(p, cr_in_panic())) continue;
        }
        cr_clean(text);
        if (why && cause != CR_PANIC && (found == CR_PANIC || cause == CR_GOOD)) {
            cause = found;
            cr_reason(page, why);
        }
        for (uint32_t end = 0; !end; ++text) {
            end = !*text;
            page[CR_TEXT + count++ % CR_TEXT_SIZE] = (uint8_t)(end ? '\n' : *text);
        }
    }
    cr_set(page, CR_COUNT, count);
    return cause;
}

/* Seconds after the start that the run was last seen alive. */
static inline uint64_t cr_alive(cr_bytes log) {
    const uint64_t start = cr_get(log, RL_START), hz = cr_get(log, RL_HZ), last = cr_get(log, RL_KICKED);
    return hz && last > start ? (last - start) / hz : 0;
}

/* How the run ended, by the loader's and the kernel's words alone. */
static inline uint32_t cr_judge(cr_bytes log, cr_bytes page) {
    const uint64_t hz = cr_get(log, RL_HZ), last = cr_get(log, RL_LAST), kicked = cr_get(log, RL_KICKED);
    const uint64_t limit = cr_get(page, CR_LIMIT);
    if (cr_like(cr_get(log, RL_END), RL_END_GOOD)) return CR_GOOD;
    if (!cr_get(log, RL_WDT_VA) || !hz || !kicked) return CR_EARLY;
    if (kicked + 2 * hz < last) return CR_HANG;
    return limit && last + hz < limit ? CR_NO_WATCH : CR_RUN_LIMIT;
}

static inline void cr_new_page(cr_bytes page) {
    if (cr_like(cr_get(page, CR_MAGIC), CR_MAGIC_VALUE)) return;
    for (uint32_t i = 0; i < CR_SIZE; i += 8)
        cr_set(page, i, 0);
    cr_set(page, CR_MAGIC, CR_MAGIC_VALUE);
}

/* Before the loader clears the log. `room`: of its text. Returns the cause; CR_GOOD: there is nothing to report, and an older
 * report stays as it is. Ends with the page ready for the next run, but for CR_LIMIT. */
static inline uint32_t cr_take(cr_bytes log, uint64_t room, cr_bytes page) {
    uint32_t cause = CR_GOOD;
    cr_new_page(page);
    if (cr_like(cr_get(log, RL_MAGIC), CR_LOG_MAGIC)) {
        const int frozen = cr_like(cr_get(page, CR_FREEZE) & ~0xffffULL, CR_FROZEN);
        cause = cr_judge(log, page);
        if (cause != CR_GOOD || frozen) {
            const uint64_t state = cr_get(page, CR_STATE);
            cr_set(page, CR_LOST, state == CR_NEW || state == CR_SAVING ? cr_get(page, CR_LOST) + 1 : 0);
            cr_reason(page, "");
            const uint32_t seen = cr_copy(log, room, page);
            cause = seen == CR_PANIC ? CR_PANIC : frozen ? CR_FREEZE_END : seen ? seen : cause;
            cr_set(page, CR_CAUSE, cause);
            cr_set(page, CR_ALIVE, cr_alive(log));
            cr_set(page, CR_STATE, state == CR_SAVING && cause != CR_FREEZE_END ? CR_HELD : CR_NEW);
        }
    }
    if (cause != CR_FREEZE_END && cr_get(page, CR_RESTARTS)) cr_set(page, CR_RESTARTS, 0);
    cr_set(page, CR_FREEZE, 0);
    cr_set(page, CR_LIMIT, 0);
    return cause;
}
#endif
