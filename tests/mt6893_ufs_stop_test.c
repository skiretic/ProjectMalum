// SPDX-License-Identifier: MIT
/* ufs_stop.h of the loader against a few registers: what Linux left running ends before the kernel is copied, and nothing is
 * touched behind a stopped clock. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define UFS_PA 0x11270000UL
#define TOPCK_PA 0x10000000UL
#define INFRA_PA 0x10001000UL
static uint32_t g_ufs[0x2300 / 4], g_mux, g_gates, g_none;
static int g_touched, g_polls, g_ends_after, g_failures;
static char g_log[512];

static uint32_t *reg(uint64_t pa) {
    if (pa == TOPCK_PA + 0xd0) return &g_mux;
    if (pa == INFRA_PA + 0xac) return &g_gates;
    if (pa < UFS_PA || pa >= UFS_PA + 0x2300) { ++g_failures; return &g_none; }
    ++g_touched;
    if (pa == UFS_PA + 0x58 && g_ends_after && ++g_polls >= g_ends_after) g_ufs[0x58 / 4] = 0;
    return &g_ufs[(pa - UFS_PA) / 4];
}
#define REG(at) (*(volatile uint32_t *)reg(at))
static void put(char c) { const size_t n = strlen(g_log); if (n + 1 < sizeof g_log) { g_log[n] = c; g_log[n + 1] = 0; } }
static void puts_(const char *s) { while (*s) put(*s++); }
static void hex(uint64_t v) { char b[24]; snprintf(b, sizeof b, "%#llx", (unsigned long long)v); puts_(b); }
#include "../boards/experimental/retroid-pocket-4-pro/boot/ufs_stop.h"

#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n%s", __LINE__, #c, g_log); ++g_failures; } } while (0)

static void run(uint32_t mux, uint32_t gates, uint32_t enabled, uint32_t requests, int ends_after) {
    memset(g_ufs, 0, sizeof g_ufs);
    g_log[0] = 0;
    g_touched = g_polls = 0;
    g_mux = mux, g_gates = gates, g_ends_after = ends_after;
    g_ufs[0x34 / 4] = enabled, g_ufs[0x58 / 4] = requests, g_ufs[0x24 / 4] = 0xffff;
    g_ufs[0x60 / 4] = g_ufs[0x80 / 4] = 1;
    stop_ufs(24000);                                /* one second is a millisecond here */
}

int main(void) {
    run(1u << 23, 0, 1, 0, 0);
    CHECK(!g_touched);
    for (int bit = 0; bit < 32; ++bit) {
        run(0, 1u << bit, 1, 0, 0);
        CHECK(!g_touched == (bit == 28 || bit == 13 || bit == 11));
    }
    run(0, 0, 0, 0, 0);
    CHECK(strstr(g_log, "stopped by Linux") && g_ufs[0x60 / 4] == 1);
    run(0, 0, 1, 0, 0);
    CHECK(strstr(g_log, "idle") && g_ufs[0x34 / 4] == 1 && !g_ufs[0x60 / 4] && !g_ufs[0x80 / 4] && !g_ufs[0x24 / 4]);
    run(0, 0, 1, 0x40, 50);                         /* a request that ends by itself */
    CHECK(strstr(g_log, "idle") && g_ufs[0x34 / 4] == 1 && !g_ufs[0x60 / 4]);
    run(0, 0, 1, 0x40, 0);                          /* and one that does not */
    CHECK(strstr(g_log, "turned off") && !g_ufs[0x34 / 4]);
    if (!g_failures) puts("mt6893_ufs_stop_test: ok");
    return g_failures != 0;
}
