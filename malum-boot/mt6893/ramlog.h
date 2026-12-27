/* The page of the RAM console: byte offsets of 64-bit fields, then text. Written by loader.c and cave.S, read by
 * read_log.py, which has its own copy of the offsets. Times are CNTVCT_EL0 values. */
#define RL_MAGIC 0x00
#define RL_COUNT 0x08       /* bytes written, also those that no longer fit */
#define RL_SIZE 0x10        /* bytes of text kept: the start, then the last RL_TAIL bytes in a ring */
#define RL_BEATS 0x18       /* trace build: rounds of the monitor core */
#define RL_WDT_PA 0x20
#define RL_WDT_VA 0x28      /* once the kernel has mapped it */
#define RL_NEXT 0x30        /* the watchdog is restarted at the first thread switch after this */
#define RL_LAST 0x38        /* and not any more from here on */
#define RL_KICKS 0x40
#define RL_START 0x48       /* when the loader started */
#define RL_TEST 0x50        /* what to break at RL_TEST_AT: RL_TEST_* */
#define RL_TEST_AT 0x58
#define RL_ALIVE 0x60       /* written over and over by the deliberate hang */
#define RL_HZ 0x68
#define RL_TEXT 0x80
#define RL_TAIL 0x4000
#define RL_TEST_HANG 1
#define RL_TEST_PANIC 2
