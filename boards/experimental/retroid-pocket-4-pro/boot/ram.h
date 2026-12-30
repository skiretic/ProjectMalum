/* SPDX-License-Identifier: MIT
 *
 * Which of the MT6893's memory macOS gets: everything from RAM_BASE to RAM_END but these holes. The kernel expects its
 * memory in one piece, so ram.c keeps it out of them. In 16 KiB pages, sorted. pack.py reads the list from this file.
 *
 * The holes are what the bootloader reserves in Linux's device tree (/reserved-memory), and a megabyte of our own. Linux's
 * other reservations up here are its own: its CMA pool and its page array. Below RAM_BASE are the bootloader, TF-A
 * and some free memory, of which pack.py uses RAM_LOW. */
#ifndef MT6893_RAM_H
#define MT6893_RAM_H

#define RAM_BASE 0x4af04000UL
#define RAM_END 0x240000000UL
#define RAM_LOW 0x49100000UL /* to RAM_BASE: nobody's, for what has to stay outside macOS's memory */

#define RAM_HOLES(X)                                                                                         \
    X(0x05ff00000, 0x05ff80000) /* PICACHU: voltage calibration */                                           \
    X(0x077ff0000, 0x078000000) /* SPM */                                                                    \
    X(0x07cfc0000, 0x080000000) /* logos, screen, TEE, hypervisor, MCUPM, SSPM, logs, EMI test */            \
    X(0x08fb00000, 0x08ff50000) /* Wi-Fi and Bluetooth: firmware */                                          \
    X(0x09fb00000, 0x09ff00000) /* SCP */                                                                    \
    X(0x0bc000000, 0x0bcf20000) /* Wi-Fi and Bluetooth: rings and buffers */                                 \
    X(0x0be0b0000, 0x0bfe40000) /* VPU, TF-A's log */                                                        \
    X(0x0bff80000, 0x0c0000000) /* TF-A's RAM dump */                                                        \
    X(0x0ffe60000, 0x0ffff0000) /* DPM */                                                                    \
    X(0x13fffc000, 0x140000000) /* DRAM calibration, its last 4 KiB */                                       \
    X(0x200000000, 0x200100000) /* ours: ramoops, RAM console, watchdog's and cores' pages */

#define BA_EARLY_MAP 0xf00UL /* in the page of the boot_args, behind them: see ram.c */
#endif
