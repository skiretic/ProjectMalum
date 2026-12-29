// SPDX-License-Identifier: MIT
/* display_takeover.h of the loader against a few registers, compiled for a start after Linux and, with FROM_BOOTLOADER, for one
 * without it. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define DISP_PA 0x14000000UL
#define GCE_PA 0x10228000UL
#define PWM_PA 0x1100E000UL
#define INFRA_PA 0x10001000UL
#define PANEL_PA 0x7e7a0000UL
#define PANEL_WIDTH 750u
#define PANEL_HEIGHT 1334u
#define PANEL_PITCH 3008u
#define BACKLIGHT 51
static uint32_t g_disp[0x4000 / 4], g_gce[0xD00 / 4], g_pwm[8], g_gate, g_none;
static int g_gce_touched, g_gate_read, g_failures;
static char g_log[1024];

static uint32_t *reg(uint64_t pa) {
    if (pa == INFRA_PA + 0x90) { ++g_gate_read; return &g_gate; }
    if (pa >= PWM_PA && pa < PWM_PA + sizeof g_pwm) return &g_pwm[(pa - PWM_PA) / 4];
    if (pa >= GCE_PA && pa < GCE_PA + sizeof g_gce) {
        ++g_gce_touched;
        if ((pa & 0x7f) == 0) g_gce[(pa - GCE_PA) / 4] = 0; /* the reset is done at once */
        return &g_gce[(pa - GCE_PA) / 4];
    }
    if (pa == DISP_PA + 0x3004) g_disp[0x3004 / 4] = 4;     /* a frame has always just ended */
    if (pa >= DISP_PA && pa < DISP_PA + sizeof g_disp) return &g_disp[(pa - DISP_PA) / 4];
    printf("FAIL: access to %#llx\n", (unsigned long long)pa);
    ++g_failures;
    return &g_none;
}
#define REG(at) (*(volatile uint32_t *)reg(at))
static void put(char c) { const size_t n = strlen(g_log); if (n + 1 < sizeof g_log) { g_log[n] = c; g_log[n + 1] = 0; } }
static void puts_(const char *s) { while (*s) put(*s++); }
static void hex(uint64_t v) { char b[24]; snprintf(b, sizeof b, "%#llx", (unsigned long long)v); puts_(b); }
#include "../boards/experimental/retroid-pocket-4-pro/boot/display_takeover.h"

#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n%s", __LINE__, #c, g_log); ++g_failures; } } while (0)

static int run(uint32_t upper_layers, uint32_t gate, uint32_t size) {
    memset(g_disp, 0, sizeof g_disp);
    memset(g_gce, 0, sizeof g_gce);
    memset(g_pwm, 0, sizeof g_pwm);
    g_log[0] = 0;
    g_gce_touched = g_gate_read = 0;
    g_gate = gate;
    g_gce[(0x100 + 3 * 0x80 + 4) / 4] = 1;                  /* thread 3 runs */
    g_disp[0x2c / 4] = 0x100 | upper_layers;
    g_disp[0x100c / 4] = 1, g_disp[0x102c / 4] = 0x101, g_disp[0x1030 / 4] = 0x20ff, g_disp[0x1038 / 4] = size;
    g_disp[0x1044 / 4] = 3000, g_disp[0x1f40 / 4] = 0x7e3b0000;
    return take_over_display(1000);
}

int main(void) {
    const uint32_t size = 1334u << 16 | 750u, gce_off = 1u << 8;
    CHECK(run(8, 0, size) && g_disp[0x1f40 / 4] == PANEL_PA && g_disp[0x1044 / 4] == PANEL_PITCH);
    CHECK(g_disp[0x2c / 4] == 0x100 && !g_gce[(0x100 + 3 * 0x80 + 4) / 4] && strstr(g_log, "gce thread 0x3"));
    CHECK(g_pwm[7] == (0x3ffu | 204u << 16) && !g_pwm[3]);
    CHECK(run(2, gce_off, size));
#ifdef FROM_BOOTLOADER
    CHECK(!g_gce_touched && strstr(g_log, "gce off") && g_disp[0x2c / 4] == 0x100);
#else
    CHECK(g_gce_touched && !g_gate_read && g_disp[0x2c / 4] == 0x102);
#endif
    CHECK(!run(2, 0, 1080u << 16 | 1920u));                 /* some other picture: nothing is changed */
    CHECK(g_disp[0x2c / 4] == 0x102 && g_disp[0x1f40 / 4] == 0x7e3b0000 && !g_gce_touched && !g_pwm[7]);
    if (!g_failures) puts("mt6893_display_takeover_test: ok");
    return g_failures != 0;
}
