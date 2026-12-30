// SPDX-License-Identifier: MIT
/* Host test of boards/experimental/retroid-pocket-4-pro/boot/fan.h: mt6893_fan_test "COMMAND LINE" DUTY checks what the fan gets, and that it never runs
 * at another speed on the way there. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t top[0x400], infra[0x400], gpio[0x400], pwm[0x400], bad;
static uint32_t want;
static const char *line;

static void put(char c) { (void)c; }
static void puts_(const char *s) { (void)s; }
static void hex(uint64_t v) { (void)v; }
static const uint8_t *command_line(uint64_t fdt, const char *key) {
    (void)fdt;
    const char *p = strstr(line, key);
    return p ? (const uint8_t *)p + strlen(key) : 0;
}
static uint32_t duty(void) {                        /* 0 to 255; 0: the fan has no power or no signal */
    if (!(gpio[0] & gpio[0x40] & 1u << 18) || gpio[0xc8] >> 8 & 15) return 0;
    if ((gpio[0x108] >> 16 & 15) != 1 || !(pwm[0] & 2) || pwm[0x1f] != 1039) return 256; /* power without a signal */
    return ((pwm[0x20] + 1) * 255 + 1039) / 1040;
}
static volatile uint32_t *reg(uint64_t at) {        /* also looks at what the access before this one did */
    if (infra[0x21]) { infra[0x24] &= ~infra[0x21]; infra[0x21] = 0; }
    if (duty() != 0 && duty() != want) ++bad;
    if (at >> 12 == 0x11006 && infra[0x24]) ++bad;  /* would hang the bus */
    uint32_t *const block = at >> 12 == 0x10000 ? top : at >> 12 == 0x10001 ? infra : at >> 12 == 0x10005 ? gpio : pwm;
    return &block[(at & 0xfff) / 4];
}
#define REG(at) (*reg(at))
#include "fan.h"

int main(int argc, char **argv) {
    if (argc != 3) return 2;
    line = argv[1]; want = (uint32_t)atoi(argv[2]);
    infra[0x24] = FAN_GATE_BITS;                    /* as Linux's shutdown leaves it */
    gpio[0x108] = 0x11121111;
    start_fan(0);
    (void)REG(0x10005000);
    if (bad || duty() != want || gpio[0x108] != 0x11111111) {
        fprintf(stderr, "FAIL: duty %u, not %u, %u bad accesses: %s\n", duty(), want, bad, line);
        return 1;
    }
    return 0;
}
