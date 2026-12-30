/* SPDX-License-Identifier: MIT
 *
 * Part of loader.c, separate for tests/mt6893_display_takeover_test.c. Needs REG, puts_, put and hex.
 *
 * Hardware facts from Linux (GPL-2.0): drivers/mailbox/mtk-cmdq-mailbox.c, drivers/gpu/drm/mediatek/mtk_disp_ovl.c
 * and mtk_disp_rdma.c, drivers/pwm/pwm-mtk-disp.c. No code taken. */
/* Command engine threads of Linux's display driver may still run and write display registers. After the bootloader the
 * engine may have no clock. Then it does nothing, and an access to it could hang the bus. */
static void stop_gce(void) {
#ifdef FROM_BOOTLOADER
    if (REG(INFRA_PA + 0x90) & 1u << 8) {
        puts_(" gce off");
        return;
    }
#endif
    for (uint64_t t = 0; t < 24; ++t) {
        const uint64_t thread = GCE_PA + 0x100 + t * 0x80;
        if (!(REG(thread + 0x04) & 1) && !REG(thread + 0x10)) continue;
        REG(thread + 0x14) = 0; /* interrupts off, then warm reset, then disable */
        REG(thread + 0x00) = 1;
        for (uint32_t n = 0; n < 100000 && REG(thread + 0x00) & 1; ++n) {
        }
        REG(thread + 0x04) = 0;
        REG(thread + 0x10) = 0;
        puts_(" gce thread ");
        hex(t);
    }
    __asm__ volatile("dsb sy");
}

/* How many frames RDMA0 finishes in 100 ms, which is 6 when the panel's 60 Hz stream runs. */
static uint32_t count_frames(uint64_t freq) {
    uint64_t start, now;
    uint32_t frames = 0;
    __asm__ volatile("isb\n mrs %0, cntvct_el0" : "=r"(start));
    REG(DISP_PA + 0x3004) = 0;
    do {
        if (REG(DISP_PA + 0x3004) & 4) {
            ++frames;
            REG(DISP_PA + 0x3004) = 0;
        }
        __asm__ volatile("isb\n mrs %0, cntvct_el0" : "=r"(now));
    } while (now - start < freq / 10);
    return frames;
}

#ifdef BACKLIGHT
/* 0 to 255, on the 1024 steps that the bootloader uses. */
static void set_backlight(void) {
    REG(PWM_PA + 0x1c) = 0x3ffu | (BACKLIGHT * 1023u / 255u) << 16;
    REG(PWM_PA + 0x0c) = 1; /* take it over with the next period */
    REG(PWM_PA + 0x0c) = 0;
}
#endif

/* The display was left running: one plane on layer 0 of OVL0_2L, and above it Linux's cursor on layer 3 of OVL0 (Linux's
 * driver must not have been shut down) or the bootloader's second plane on layer 1. Point the plane at our buffer.
 * Returns 0 if this is not what is there. */
static int take_over_display(uint64_t freq) {
    const uint32_t size = REG(DISP_PA + 0x1038);
    puts_("[loader] display: ovl ");
    hex(REG(DISP_PA + 0x100c));
    puts_(" layers ");
    hex(REG(DISP_PA + 0x102c));
    puts_(" con ");
    hex(REG(DISP_PA + 0x1030));
    puts_(" size ");
    hex(size);
    puts_(" pitch ");
    hex(REG(DISP_PA + 0x1044));
    puts_(" address ");
    hex(REG(DISP_PA + 0x1f40));
    puts_(" backlight ");
    hex(REG(PWM_PA));
    put(' ');
    hex(REG(PWM_PA + 0x1c));
    puts_(" frames in 100 ms ");
    hex(count_frames(freq));
    put('\n');
    if (!(REG(DISP_PA + 0x100c) & 1) || !(REG(DISP_PA + 0x102c) & 1) ||
        size != (PANEL_HEIGHT << 16 | PANEL_WIDTH) || (REG(DISP_PA + 0x1030) & 0xf000) != 0x2000)
        return 0;
    puts_("[loader] display:");
    stop_gce();
#ifdef FROM_BOOTLOADER
    REG(DISP_PA + 0x002c) &= ~0xfu; /* nothing above the plane */
#else
    REG(DISP_PA + 0x002c) &= ~8u; /* no cursor */
#endif
    REG(DISP_PA + 0x1044) = PANEL_PITCH;
    REG(DISP_PA + 0x1f40) = PANEL_PA;
    __asm__ volatile("dsb sy");
    const uint32_t frames = count_frames(freq);
#ifdef BACKLIGHT
    set_backlight();
#endif
    puts_(" now address ");
    hex(REG(DISP_PA + 0x1f40));
    puts_(" frames in 100 ms ");
    hex(frames);
    put('\n');
    return frames != 0;
}
