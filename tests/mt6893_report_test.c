// SPDX-License-Identifier: MIT
/* Runs what the loader does at a start on a dump of the console and its page: FILE holds 0x2000e0000 to 0x200100000. */
#include <stdio.h>
#include <stdlib.h>
#include "crash_report.h"

int main(int argc, char **argv) {
    static _Alignas(16) uint8_t memory[0x20000];
    FILE *f = fopen(argv[argc - 1], "r+b");
    if (argc != 2 || !f || fread(memory, 1, sizeof memory, f) != sizeof memory) return 2;
    const uint32_t cause = cr_take(memory, 0x14000 - RL_TEXT, memory + 0x18000);
    rewind(f);
    if (fwrite(memory, 1, sizeof memory, f) != sizeof memory || fclose(f)) return 2;
    printf("%u %s\n", cause, cr_cause(cause));
    return 0;
}
