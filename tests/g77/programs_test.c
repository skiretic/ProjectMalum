/* SPDX-License-Identifier: MIT */
/* gpu_programs.h: which program draws with the GPU */
#include "gpu_programs.h"
#include <stdio.h>
int main(void) {
    static const struct { const char *text, *program; int want; } t[] = {
        {"", "Chess", -1},
        {"cpu Chess\n", "Chess", 0},
        {"cpu Chess", "Chess", 0}, /* no end of line */
        {"cpu Chess\n", "Che", -1},
        {"cpu Che\n", "Chess", -1},
        {"gpu Activity Monitor\ncpu *\n", "Activity Monitor", 1},
        {"gpu Activity Monitor\ncpu *\n", "Chess", 0},
        {"cpu *\ngpu Chess\n", "Chess", 0}, /* the first line counts */
        {"# cpu Chess\n\n\r\n  cpu\t Google Chrome Helper (GPU)  \r\n", "Google Chrome Helper (GPU)", 0},
        {"# cpu Chess\n", "Chess", -1},
        {"cpu\ngpu\ncpu \ncpuChess\ncpux Chess\n", "Chess", -1},
        {"cpu\n", "", -1},
    };
    int bad = 0;
    for (unsigned i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        const int got = malum_program_rule(t[i].text, t[i].program);
        if (got != t[i].want) bad++, printf("case %u: %d, should be %d\n", i, got, t[i].want);
    }
    printf("programs: %s\n", bad ? "FAILED" : "PASSED");
    return bad != 0;
}
