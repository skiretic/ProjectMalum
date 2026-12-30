/* SPDX-License-Identifier: MIT
 *
 * The kernel's console on a panel that is mounted turned (pack.py --screen console). XNU's text painter cannot turn its
 * output, so it draws into a landscape picture in cacheable RAM, and this copies what changed to the panel.
 *
 * Everything happens in vcputc_options, between its lock and its unlock: when a character has been printed, it is on the
 * panel. Nothing waits for a timer or a thread, so a hang or a panic that follows cannot hold back the last lines.
 * A character costs three cells of 8x16 pixels. Only a scroll copies the whole picture, and it moves SCROLL_ROWS rows at
 * once, so that it is rare.
 *
 * Several cores: the lock is held from before the text is drawn until its copy has reached memory, and it covers all state
 * here. gc_enable is the one place that draws without it; screen_enable() makes up for that.
 *
 * Only .text of this file reaches the kernelcache, so its state is in the RAM console's page (ramlog.h). */
#include <stdint.h>
#include "ramlog.h"
#include "../kext/rotate.h"
#include "screen.h"

#define HIDDEN __attribute__((visibility("hidden")))
#define CELL_WIDTH 8u
#define CELL_HEIGHT 16u
#define SCROLL_ROWS 12u
#define THREAD_CPU 400 /* the thread's core, low 16 bits, as the debugger compares it with debugger_cpu */
#define MAP_WRITE_COMBINED 6u /* VM_WIMG_WCOMB: Device-GRE in this kernel */

extern volatile uint64_t *g_pl011_base HIDDEN;
/* osfmk/console/video_console.c, addresses in el1_only.py */
extern volatile uint32_t gc_x HIDDEN, gc_y HIDDEN, gc_enabled HIDDEN, gc_escape HIDDEN, gc_columns HIDDEN,
    gc_rows HIDDEN;
extern volatile uint32_t vc_background HIDDEN, panics HIDDEN, debugger_entries HIDDEN, debugger_cpu HIDDEN;
extern uint8_t *gc_attributes HIDDEN, *gc_characters HIDDEN, *gc_colors HIDDEN;
extern volatile uint8_t gc_color HIDDEN;
extern void lck_ticket_lock(void *lock, void *group) HIDDEN, lck_ticket_unlock(void *lock) HIDDEN;
extern void *kernel_memmove(void *to, const void *from, uint64_t size) HIDDEN;
extern void gc_scroll_up(uint32_t top, uint32_t bottom) HIDDEN;
extern void panic(const char *format, ...) HIDDEN;
extern const char screen_test_text[] HIDDEN;
extern uint64_t io_map(uint64_t pa, uint64_t size, uint32_t flags, uint32_t protection,
                       uint32_t unmappable) HIDDEN;

static inline volatile uint64_t *field(uint32_t at) {
    return g_pl011_base + at / 8;
}
static inline int turned(void) {
    return g_pl011_base && *field(RL_PANEL_VA);
}
static inline uint64_t ticks(void) {
    uint64_t t;
    __asm__ volatile("isb\n mrs %0, cntvct_el0" : "=r"(t));
    return t;
}

static void copy(uint32_t x, uint32_t y, uint32_t width, uint32_t height) {
    const struct rotation r = {
        (const void *)*field(RL_PICTURE_VA),
        (void *)*field(RL_PANEL_VA),
        PICTURE_PITCH,
        PANEL_PITCH,
        PICTURE_WIDTH,
        PICTURE_HEIGHT,
    };
    rotate_rect(&r, x, y, width, height);
}
static void copy_cell(uint32_t x, uint32_t y) {
    copy(x * CELL_WIDTH, y * CELL_HEIGHT, CELL_WIDTH, CELL_HEIGHT);
}

/* In place of initialize_screen's call of io_map. The picture is part of the memory below topOfKernelData, which the
 * kernel has mapped already, cacheable. The panel is mapped here, once, in the way the picture would have been. */
HIDDEN uint64_t screen_map(uint64_t pa, uint64_t size, uint32_t flags, uint32_t protection,
                           uint32_t unmappable) {
    if (!g_pl011_base || !*field(RL_PANEL_PA) || pa != *field(RL_PICTURE_PA))
        return io_map(pa, size, flags, protection, unmappable);
    if (!*field(RL_PANEL_VA))
        *field(RL_PANEL_VA) =
            io_map(*field(RL_PANEL_PA), PANEL_SIZE, MAP_WRITE_COMBINED, protection, unmappable);
    *field(RL_COPY_ALL) = 1;
    return *field(RL_PICTURE_VA);
}

/* In place of gc_enable's last step, gc_enabled = 1. It has cleared the picture without the lock: copy all of it with the
 * next character, on whichever core. If the text was already on, another core may have copied a half cleared picture;
 * this comes after the clearing, so that copy is not the last. */
HIDDEN void screen_enable(void) {
    __asm__ volatile("dmb sy");
    if (turned()) *field(RL_COPY_ALL) = 1;
    __asm__ volatile("dmb sy");
    gc_enabled = 1;
}

/* A panic stops the other cores and prints from one, the debugger's. What it interrupted, here or there, may hold the
 * lock and will never go on. A core that could not be stopped may still finish its character: give it time, then take
 * the lock. Ticket lock: byte 10 is served, bit 0 of it a flag, byte 11 is the next ticket. */
static void free_lock_in_panic(void *lock) {
    volatile uint8_t *const ticket = (volatile uint8_t *)lock + 10;
    const uint8_t *thread;
    __asm__ volatile("mrs %0, tpidr_el1" : "=r"(thread));
    if (!panics || !debugger_entries || debugger_cpu != *(const volatile uint16_t *)(thread + THREAD_CPU))
        return;
    uint64_t freq;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
    for (const uint64_t from = ticks(); (ticket[0] & 0xfeu) != ticket[1];) {
        if (ticks() - from < freq / 10) continue;
        ticket[0] = ticket[1];
        if (turned()) *field(RL_COPY_ALL) = 1;
        break;
    }
}

HIDDEN void screen_lock(void *lock, void *group) {
    free_lock_in_panic(lock);
    lck_ticket_lock(lock, group);
    if (turned()) *field(RL_CURSOR) = gc_x | (uint64_t)gc_y << 16 | (uint64_t)!!gc_escape << 32;
    if (g_pl011_base && *field(RL_TEST) == RL_TEST_PANIC_CONSOLE && !panics && ticks() >= *field(RL_TEST_AT))
        panic(screen_test_text);
}

HIDDEN void screen_unlock(void *lock) {
    if (turned() && gc_enabled) {
        const uint64_t start = ticks(), before = *field(RL_CURSOR);
        const uint32_t x = gc_x, y = gc_y, old_x = before & 0xffff, old_y = before >> 16 & 0xffff;
        /* The end of an escape sequence may have changed anything. */
        const int all = *field(RL_COPY_ALL) || (before >> 32 && !gc_escape);
        if (all) {
            *field(RL_COPY_ALL) = 0;
            __asm__ volatile("dmb sy"); /* screen_enable: the clearing is visible before the flag */
            copy(0, 0, PICTURE_WIDTH, PICTURE_HEIGHT);
        } else {
            copy_cell(old_x, old_y); /* the character, or the old cursor */
            if (x != old_x || y != old_y) copy_cell(x, y);
            if (x && (y != old_y || x - 1 != old_x)) copy_cell(x - 1, y); /* a character after a line wrap */
        }
        __asm__ volatile("dsb st");
        const uint64_t took = ticks() - start;
        const uint32_t to = all ? RL_FULL_COPIES : RL_CELL_COPIES;
        *field(to) += 1;
        *field(to + 8) += took;
        if (took > *field(to + 16)) *field(to + 16) = took;
    }
    lck_ticket_unlock(lock);
}

/* In place of the two calls of gc_scroll_up(top, bottom) for a line feed and a line wrap. Returns the row below the one
 * where the text goes on, which is bottom as long as only one row scrolls. */
HIDDEN uint32_t screen_scroll(uint32_t top, uint32_t bottom) {
    if (!turned() || bottom < top + 3 * SCROLL_ROWS) {
        gc_scroll_up(top, bottom);
        if (turned()) *field(RL_COPY_ALL) = 1;
        return bottom;
    }
    const uint64_t start = ticks();
    const uint64_t keep = bottom - top - SCROLL_ROWS, row = CELL_HEIGHT * PICTURE_PITCH;
    uint8_t *const picture = (uint8_t *)*field(RL_PICTURE_VA) + top * row;
    kernel_memmove(picture, picture + SCROLL_ROWS * row, keep * row);
    const uint64_t color = vc_background | (uint64_t)vc_background << 32;
    for (uint64_t *p = (uint64_t *)(picture + keep * row), *end = p + SCROLL_ROWS * row / 8; p < end; ++p)
        *p = color;
    const uint64_t columns = gc_columns;
    if (columns && bottom <= gc_rows) { /* what is on the screen, which later scrolls and escapes use */
        uint8_t *const parts[3] = {gc_attributes, gc_characters, gc_colors};
        const uint8_t blank[3] = {0, ' ', gc_color};
        for (uint32_t i = 0; i < 3; ++i) {
            uint8_t *const part = parts[i] + top * columns;
            kernel_memmove(part, part + SCROLL_ROWS * columns, keep * columns);
            for (uint64_t k = keep * columns; k < (keep + SCROLL_ROWS) * columns; ++k)
                part[k] = blank[i];
        }
    }
    *field(RL_SCROLLS) += 1;
    *field(RL_SCROLLS + 8) += ticks() - start;
    *field(RL_COPY_ALL) = 1;
    return bottom - (SCROLL_ROWS - 1);
}
