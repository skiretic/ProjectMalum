// SPDX-License-Identifier: MIT
/* Host test of boards/experimental/retroid-pocket-4-pro/boot/usb_halt.h against a small model of the USB block. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define XHCI_PA 0x11200000UL
#define IPPC_PA 0x11203e00UL
#define INFRA_PA 0x10001000UL
#define TOPCK_PA 0x10000000UL
#define HZ 13000000u
#define RUNNING UINT64_MAX

static uint32_t gates, muxes[2], ippc[64], usb[0x4000 / 4], scratch;
static uint64_t now, halt_ticks, stopped_at;
static unsigned bad, usb_accesses, queue_stops;
static char text[2048];

static uint64_t ticks(void) { return now += 100; }
static void put(char c) { const size_t n = strlen(text); if (n + 1 < sizeof text) text[n] = c; }
static void puts_(const char *s) { while (*s) put(*s++); }
static void hex(uint64_t v) { char b[24]; snprintf(b, sizeof b, "0x%llx", (unsigned long long)v); puts_(b); }

/* Every access comes through here first, so the state catches up with what was written before. */
static volatile uint32_t *reg(uint64_t at) {
    if (at == INFRA_PA + 0xac) return &gates;
    if (at == TOPCK_PA + 0xa0) return &muxes[0];
    if (at == TOPCK_PA + 0xb0) return &muxes[1];
    if (at - XHCI_PA < sizeof usb) {
        if (gates & 0x80000002 || muxes[0] >> 31 || muxes[1] & 0x80) ++bad; /* would hang the bus */
        if (at >= IPPC_PA && at - IPPC_PA < sizeof ippc) return &ippc[(at - IPPC_PA) / 4];
        if (at >= XHCI_PA + 0x1000) {
            if (ippc[2] & 1) ++bad;                 /* the device side has no power */
            volatile uint32_t *const r = &usb[(at - XHCI_PA) / 4];
            if (*r == 4 && queue_stops) *r = 0;     /* a queue that was told to stop */
            return r;
        }
        ++usb_accesses;
        if (!(usb[0x20 / 4] & 1)) {
            if (stopped_at == RUNNING) stopped_at = now;
            if (now - stopped_at >= halt_ticks) usb[0x24 / 4] |= 1;
        }
        return &usb[(at - XHCI_PA) / 4];
    }
    ++bad;
    return &scratch;
}
#define REG(at) (*reg(at))
#include "usb_halt.h"

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %d: %s\n%s", __LINE__, #c, text); return 1; } } while (0)

static void start(void) {
    gates = 0x04000000; muxes[0] = 0x01010101; muxes[1] = 0x1;
    memset(ippc, 0, sizeof ippc); memset(usb, 0, sizeof usb); memset(text, 0, sizeof text);
    usb[0] = 0x01100020; usb[0x20 / 4] = 0x40d; usb[0x24 / 4] = 0x10; usb[0x420 / 4] = 0xe03;
    ippc[0x50 / 4] = 0xacc; ippc[2] = 1; queue_stops = 1;
    now = 0; stopped_at = RUNNING; halt_ticks = HZ / 1000; bad = usb_accesses = 0;
}

int main(void) {
    start();                                        /* as Linux leaves it with a hub attached */
    halt_usb(HZ);
    CHECK(!bad && usb[0x20 / 4] == 0x40c && usb[0x24 / 4] == 0x11 && strstr(text, ", halted\n"));
    CHECK(usb[0x420 / 4] == 0xe03 && ippc[0x50 / 4] == 0xacc && ippc[1] == 0); /* port and role untouched */

    start(); halt_ticks = HZ;                       /* never halts in time: go on after 20 ms */
    halt_usb(HZ);
    CHECK(!bad && strstr(text, "STILL RUNNING") && now >= HZ / 50 && now < HZ / 40);

    for (int i = 0; i < 4; ++i) {                   /* a stopped clock each: no access to the block */
        start();
        if (i == 0) gates |= 2; else if (i == 1) gates |= 1u << 31;
        else if (i == 2) muxes[0] |= 1u << 31; else muxes[1] |= 0x80;
        halt_usb(HZ);
        CHECK(!bad && !usb_accesses && strstr(text, "no clock"));
    }
    start(); ippc[1] = 1; ippc[2] = 0; ippc[0x50 / 4] = 0x18c8; /* a gadget: only its running queues are stopped */
    usb[0x1c10 / 4] = 0x0808; usb[0x1510 / 4] = 0x8000; usb[0x1630 / 4] = 0x8000; usb[0x1680 / 4] = 0x1;
    usb[0x1690 / 4] = 0x8000;                       /* not one of the 8 endpoints */
    halt_usb(HZ);
    CHECK(!bad && !usb_accesses && !usb[0x1510 / 4] && !usb[0x1630 / 4] && usb[0x1680 / 4] == 1 && usb[0x1690 / 4] == 0x8000);
    CHECK(strstr(text, " out 0x3 stopped in 0x1 stopped\n") && ippc[0x50 / 4] == 0x18c8);
    start(); ippc[1] = 1; ippc[2] = 1;              /* neither side has power */
    halt_usb(HZ);
    CHECK(!bad && !usb_accesses && strstr(text, ", off"));
    start(); usb[0] = 0xffffffff;
    halt_usb(HZ);
    CHECK(!bad && usb_accesses == 1 && usb[0x20 / 4] == 0x40d);
    puts("mt6893 loader USB: ok");
    return 0;
}
