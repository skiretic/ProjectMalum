/* SPDX-License-Identifier: MIT
 *
 * Sizes in pixels and bytes. The panel is mounted turned; the kernel draws a landscape picture in RAM. pack.py has its
 * own copy of the sizes in bytes. */
#define PANEL_WIDTH 750
#define PANEL_HEIGHT 1334
#define PANEL_PITCH 3008
#define PANEL_SIZE 0x3f0000
#define PICTURE_WIDTH PANEL_HEIGHT
#define PICTURE_HEIGHT PANEL_WIDTH
#define PICTURE_PITCH 5376 /* a multiple of 64 */
