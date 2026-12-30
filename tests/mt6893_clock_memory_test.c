// SPDX-License-Identifier: MIT
/* Host test of boards/experimental/retroid-pocket-4-pro/boot/clock_memory.h: reads a device tree from stdin, and writes the clock
 * firmware's memory, filled with a whole table before, as forget_old_table() left it. */
#include <stdint.h>
#include <stdio.h>

static void puts_(const char *s) { fputs(s, stderr); }
static void hex(uint64_t v) { (void)v; }
#include "command_line.h" /* the function of that name, out of loader.c */
#include "fuses.h"
#include "clock_memory.h"

int main(void) {
    static _Alignas(8) uint8_t in[0x300000];
    static _Alignas(8) uint32_t sram[0x1400 / 4];
    const size_t n = fread(in, 1, sizeof in, stdin);
    if (n < 0x200) return 2;
    for (uint32_t at = 0; at < 0x1400; at += 4)
        sram[at / 4] = 0xc0000000u | at;
    sram[0] = sram[2] = sram[0x2a0 / 4] = 0x55aa55aa;
    sram[1] = sram[3] = 0xaa55aa55;
    for (uint32_t c = 0; c < 3; ++c) {
        for (uint32_t r = 0; r < 16; ++r)
            sram[CLOCK_TABLE(c) / 4 + r] = (150 - r) << 16 | (2000 - 50 * r);
        sram[CLOCK_WANTED(c) / 4] = 6;
    }
    if (!clock_usable((uint64_t)sram, 0)) return 3;
    forget_old_table((uint64_t)in, 0); /* QEMU */
    forget_old_table((uint64_t)in, (uint64_t)sram);
    return fwrite(sram, 1, sizeof sram, stdout) != sizeof sram;
}
