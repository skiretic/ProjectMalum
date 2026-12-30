/* SPDX-License-Identifier: MIT
 *
 * Part of loader.c, separate for tests/mt6893_ufs_stop_test.c. Needs REG, puts_, put and hex.
 *
 * If Linux keeps the UFS link up over kexec (drivers/README.md), its controller still has Linux's request lists. End
 * what is in them before the kernel is copied over their memory: a request in progress would write into the kernel, or
 * store parts of it. Waits first, since the device finishes a request in milliseconds. If one does not end, the
 * controller is turned off, and macOS then has no UFS. Nothing else changes: no reset, and the link stays up.
 * A register access without the block's clocks may never return, so these come first. Without them it does nothing.
 *
 * Sources of the registers: drivers/experimental/mt6893/ufs_proto.hpp. */
static uint64_t ufs_ticks(void) {
    uint64_t now;
    __asm__ volatile("isb\n mrs %0, cntvct_el0" : "=r"(now));
    return now;
}

static int ufs_wait_idle(uint64_t ticks) {
    const uint64_t start = ufs_ticks();
    while (REG(UFS_PA + 0x58) | REG(UFS_PA + 0x78)) /* the doorbells of both lists */
        if (ufs_ticks() - start > ticks) return 0;
    return 1;
}

static void stop_ufs(uint64_t freq) {
#ifdef TOPCK_PA
    const uint32_t mux = REG(TOPCK_PA + 0xd0), gates = REG(INFRA_PA + 0xac);
    puts_("[loader] UFS: clock ");
    hex(mux);
    puts_(" gates ");
    hex(gates);
    if (mux & 1u << 23 || gates & (1u << 28 | 1u << 13 | 1u << 11)) {
        puts_(", off\n");
        return;
    }
#else
    puts_("[loader] UFS:");
#endif
    puts_(" enable ");
    hex(REG(UFS_PA + 0x34));
    puts_(" status ");
    hex(REG(UFS_PA + 0x30));
    if (!(REG(UFS_PA + 0x34) & 1)) {
        puts_(", stopped by Linux\n");
        return;
    }
    puts_(" requests ");
    hex(REG(UFS_PA + 0x58));
    REG(UFS_PA + 0x24) = 0; /* no interrupts */
    if (ufs_wait_idle(freq)) {
        REG(UFS_PA + 0x60) = 0; /* stop both lists */
        REG(UFS_PA + 0x80) = 0;
        __asm__ volatile("dsb sy");
        puts_(", idle\n");
        return;
    }
    REG(UFS_PA + 0x34) = 0;
    const uint64_t start = ufs_ticks();
    while (REG(UFS_PA + 0x34) & 1 && ufs_ticks() - start < freq / 10) {
    }
    puts_(REG(UFS_PA + 0x34) & 1 ? ", STILL RUNNING\n" : ", busy: turned off\n");
}

#ifdef UFS_PCI_CONFIG
/* QEMU's controller is a PCI device: give it its address, and with UFS_RUNNING bring up the link as Linux would. */
static void set_up_qemu_ufs(uint64_t freq) {
    REG(UFS_PCI_CONFIG + 0x10) = (uint32_t)UFS_PA;
    REG(UFS_PCI_CONFIG + 0x14) = 0;
    REG(UFS_PCI_CONFIG + 0x04) = 6; /* memory and bus master */
    __asm__ volatile("dsb sy");
#ifdef UFS_RUNNING
    REG(UFS_PA + 0x34) = 1;
    const uint64_t start = ufs_ticks();
    while (!(REG(UFS_PA + 0x34) & 1) && ufs_ticks() - start < freq) {
    }
    REG(UFS_PA + 0x90) = 0x16; /* link startup */
    while (!(REG(UFS_PA + 0x30) & 1) && ufs_ticks() - start < freq) {
    }
    REG(UFS_PA + 0x20) = REG(UFS_PA + 0x20);
#else
    (void)freq;
#endif
}
#endif
