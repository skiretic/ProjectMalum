// SPDX-License-Identifier: MIT
/* Host test of boards/experimental/retroid-pocket-4-pro/boot/fuses.h: reads a device tree from stdin, writes what pass_fuses() left in the page. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void puts_(const char *s) { fputs(s, stderr); }
static void hex(uint64_t v) { (void)v; }
#include "fuses.h"

int main(void) {
    static _Alignas(8) uint8_t page[0x1000], in[0x300000];
    const size_t n = fread(in, 1, sizeof in, stdin);
    uint8_t *const tree = aligned_alloc(8, (n + 7) & ~(size_t)7);  /* its end is the end of what may be read */
    if (!tree) return 2;
    memcpy(tree, in, n);
    pass_fuses((uint64_t)tree, (uint64_t)page);
    free(tree);
    return fwrite(page, 1, sizeof page, stdout) != sizeof page;
}
