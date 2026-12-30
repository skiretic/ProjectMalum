/* SPDX-License-Identifier: MIT
 *
 * The clock firmware's memory keeps its content over a warm restart, often but not always, while the first bootloader loads
 * the firmware itself anew. What is there may then be the table of the system before, and the new firmware knows nothing
 * of it. Clearing its guard words shows that to cores.c and to the kext's mt6893_clock_start.cpp.
 *
 * Under a firmware that works with its table this would be wrong, so not if a Linux ran since the reset: its kexec says so in
 * the device tree, our record of its sensors is in the command line, and the bootloader's fuse values are not there.
 *
 * Sources of the memory's layout: drivers/experimental/mt6893/mt6893_clock_start.cpp. */
#include "cores.h"

static int linux_ran(uint64_t fdt) {
    uint32_t length = 0;
    return command_line(fdt, "linux,booted-from-kexec") || command_line(fdt, "macos.thermal=") ||
           !find_fuses(fdt, &length);
}

static void forget_old_table(uint64_t fdt, uint64_t sram) {
    static const uint16_t guards[] = {0, 4, 8, 12, 0x2a0};
    if (!sram) return;
    if (linux_ran(fdt)) {
        puts_("[loader] this image is for a start without Linux; the clock firmware's table stays\n");
        return;
    }
    puts_(clock_usable(sram, 0) ? "[loader] clock firmware: a table from before the restart, cleared\n"
                                : "[loader] clock firmware: no table\n");
    for (uint32_t i = 0; i < 5; ++i)
        clock_write(sram, guards[i], 0);
    for (uint32_t c = 0; c < 3; ++c)
        clock_write(sram, CLOCK_POWER(c), 0);
}
