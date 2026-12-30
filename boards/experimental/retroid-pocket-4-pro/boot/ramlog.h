/* SPDX-License-Identifier: MIT
 *
 * The page of the RAM console: byte offsets of 64-bit fields, then text. Written by loader.c and cave.S, read by
 * read_log.py, which has its own copy of the offsets. Times are CNTVCT_EL0 values. */
#define RL_MAGIC 0x00
#define RL_COUNT 0x08 /* bytes written, also those that no longer fit */
#define RL_SIZE 0x10  /* bytes of text kept: the start, then the last RL_TAIL bytes in a ring */
#define RL_BEATS 0x18 /* trace build: rounds of the monitor core */
#define RL_WDT_PA 0x20
#define RL_WDT_VA 0x28 /* once the kernel has mapped it */
#define RL_NEXT 0x30   /* the next watchdog restart and look at the display: first thread switch after this */
#define RL_LAST 0x38   /* and not any more from here on */
#define RL_KICKS 0x40
#define RL_START 0x48 /* when the loader started */
#define RL_TEST 0x50  /* what to break at RL_TEST_AT: RL_TEST_* */
#define RL_TEST_AT 0x58
#define RL_ALIVE 0x60 /* written over and over by the deliberate hang */
#define RL_HZ 0x68
#define RL_DISP_PA 0x70 /* display registers, 0 if the display is not in use */
#define RL_DISP_VA 0x78
#define RL_CHECKS 0x80    /* how often the kernel looked at the display, once a second */
#define RL_FRAMES 0x88    /* and how often a frame had been finished since the last look */
#define RL_FRAME_AT 0x90  /* the last such time */
#define RL_SCANOUT 0x98   /* the address on screen */
#define RL_KICKED 0xa0    /* the last watchdog restart */
#define RL_UNKNOWN 0xa8   /* instructions that the EL1 shim did not know (message.c) */
#define RL_REWRITTEN 0xb0 /* code pages that it rewrote */
#define RL_CRUMBS 0xb8    /* its other messages */
#define RL_SEEN 0xc0      /* the first RL_SEEN_WORDS different unknown instructions, 32 bits each */
#define RL_SEEN_WORDS 12
#define RL_STORM                                                                                             \
    0xf0 /* the last message about an interrupt << 32, and how often it has come since RL_STORM_AT */
#define RL_STORM_AT 0xf8
#define RL_PANEL_PA 0x100 /* the panel's buffer if a landscape picture is copied to it (screen.c), else 0 */
#define RL_PANEL_VA 0x108 /* once the kernel has mapped it */
#define RL_PICTURE_PA 0x110
#define RL_PICTURE_VA 0x118
#define RL_COPY_ALL 0x120    /* the next character copies the whole picture */
#define RL_CURSOR 0x128      /* before a character: column, row << 16, inside an escape sequence << 32 */
#define RL_FULL_COPIES 0x130 /* number, time in all, longest time */
#define RL_CELL_COPIES 0x148 /* the same for single characters */
#define RL_SCROLLS 0x160     /* number, time in all, without the copy */
#define RL_END 0x178 /* RL_END_GOOD once macOS has stopped its devices for an orderly restart or halt */
#define RL_END_GOOD 0x444e454433393836ULL
#define RL_TEXT 0x180
#define RL_TAIL 0x4000
#define RL_TEST_HANG 1
#define RL_TEST_PANIC 2
#define RL_TEST_PANIC_CONSOLE 3 /* with the video console's lock held */
