/* Which programs draw with the GPU. The owner of the machine decides in a text file, without a new plug-in or kext:
 *   cpu NAME   that program gets no device from this plug-in and draws with the CPU
 *   gpu NAME   that program gets one
 * NAME is the program's whole name, spaces included, or * for every program. The first line that fits counts; # starts a
 * comment line. Without the file or a line that fits, the program gets a device, if the kext lets it in. The file lies
 * beside the plug-in, where sandboxed programs can read, too. */
#pragma once
#include <string.h>
#define MALUM_GPU_PROGRAMS "/Library/GPUBundles/gpu-programs.txt"

/* 1: with the GPU, 0: with the CPU, -1: no line says so */
static inline int malum_program_rule(const char *text, const char *program) {
    const size_t want = strlen(program);
    while (*text) {
        const size_t line = strcspn(text, "\r\n");
        const char *p = text, *end = text + line;
        while (p < end && (*p == ' ' || *p == '\t'))
            p++;
        while (end > p && (end[-1] == ' ' || end[-1] == '\t'))
            end--;
        const int gpu = end - p > 4 && !strncmp(p, "gpu", 3), cpu = end - p > 4 && !strncmp(p, "cpu", 3);
        if ((gpu || cpu) && (p[3] == ' ' || p[3] == '\t')) {
            for (p += 4; *p == ' ' || *p == '\t';)
                p++;
            const size_t n = (size_t)(end - p);
            if ((n == 1 && *p == '*') || (n == want && !strncmp(p, program, n))) return gpu;
        }
        text += line;
        text += strspn(text, "\r\n");
    }
    return -1;
}
