// SPDX-License-Identifier: MIT
/* Host test of boards/experimental/retroid-pocket-4-pro/boot/cores.h's choice of a clock, on a model of the SRAM that Linux leaves behind. */
#include <stdio.h>
#include <string.h>

#include "cores.h"

#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            printf("%s:%d: %s\n", __FILE__, __LINE__, #cond);                                                \
            return 1;                                                                                        \
        }                                                                                                    \
    } while (0)

static uint32_t sram[0x1400 / 4];
static const uint64_t at = (uint64_t)sram;

/* Rows of 100 MHz and one voltage step each, the fastest at top. */
static void linux_leaves(uint32_t top) {
    memset(sram, 0, sizeof sram);
    sram[0] = sram[2] = sram[0x2a0 / 4] = 0x55aa55aau;
    sram[1] = sram[3] = 0xaa55aa55u;
    for (uint32_t c = 0; c < 3; ++c)
        for (uint32_t i = 0; i < CLOCK_ROWS; ++i) sram[CLOCK_TABLE(c) / 4 + i] = (160 - i) << 16 | (top - i * 100);
}

int main(void) {
    linux_leaves(2000);
    CHECK(clock_usable(at, 0) && clock_usable(at, 1) && clock_usable(at, 2));
    CHECK(clock_row(at, 0, 2000) == 0 && clock_row(at, 0, 2600) == 0);
    CHECK(clock_row(at, 0, 1999) == 1 && clock_row(at, 0, 1300) == 7 && clock_row(at, 0, 500) == 15);
    CHECK(clock_row(at, 0, 499) == CLOCK_KEEP); /* nothing that slow: leave it alone, never round up */

    sram[CLOCK_POWER(0) / 4] = CLOCK_ON;
    sram[CLOCK_POWER(1) / 4] = CLOCK_OFF;
    sram[CLOCK_NOW(0) / 4] = 3;
    sram[CLOCK_WANTED(0) / 4] = 15;
    sram[CLOCK_KHZ(0) / 4] = 1700000;
    CHECK(clock_state(at, 0) == (1700000ULL << 32 | 1u << 16 | 3u << 8 | 15u));
    sram[CLOCK_POWER(2) / 4] = 0; /* the firmware has acted on the last message */
    CHECK((clock_state(at, 1) >> 16 & 3) == POWER_OFF_ASKED && (clock_state(at, 2) >> 16 & 3) == POWER_SETTLED);
    sram[CLOCK_POWER(2) / 4] = 1;
    CHECK((clock_state(at, 2) >> 16 & 3) == POWER_ODD);

    sram[CLOCK_WANTED(0) / 4] = 16; /* not a row */
    CHECK(!clock_usable(at, 0) && clock_usable(at, 1));
    linux_leaves(2000);
    sram[1] ^= 1; /* no table of Linux's */
    CHECK(!clock_usable(at, 0));
    linux_leaves(2000);
    sram[CLOCK_TABLE(1) / 4 + 5] += 200; /* not falling */
    CHECK(clock_usable(at, 0) && !clock_usable(at, 1));
    linux_leaves(2000);
    sram[CLOCK_TABLE(0) / 4] = (MAX_VOLT_STEPS + 1) << 16 | 2000;
    CHECK(!clock_usable(at, 0));
    linux_leaves(2700); /* faster than any core of this chip */
    CHECK(!clock_usable(at, 0));

    for (uint32_t core = 0; core < CORES_MAX; ++core) CHECK(core_cluster(core) == (core < 4 ? 0u : core < 7 ? 1u : 2u));
    CHECK(CORES_PA + (CH_CLUSTERS + 1) * 8 <= (uint64_t)CORE_RECORD(CORES_PA, 0));
    CHECK((uint64_t)CORE_RECORD(CORES_PA, CORES_MAX) <= CORE_STACK_TOP(CORES_PA, 0) - 0x200);
    CHECK(CORE_STACK_TOP(CORES_PA, CORES_MAX - 1) <= 0x200100000ULL && CR_LOOP * 8 < 0x100);
    CHECK(same_time(0, 13, 13000000) && same_time(13, 0, 13000000) && !same_time(0, 14, 13000000));
    CHECK(same_time(-5, 5, 13000000) && !same_time(INT64_MIN, 0, 13000000) && !same_time(INT64_MAX, -1, 13000000));
    puts("mt6893 cores: ok");
    return 0;
}
