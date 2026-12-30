/* SPDX-License-Identifier: MIT
 *
 * Copies rectangles of a landscape picture to a portrait panel that is mounted turned: pixel (x, y) of the picture goes
 * to pixel (height - 1 - y, x) of the panel. 32 bits per pixel. No state, no floating point, no library calls: used by
 * the loader, by the kernel's console (screen.c), and usable from a driver. */
#ifndef MT6893_ROTATE_H
#define MT6893_ROTATE_H
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct rotation {
    const void *picture;                 /* width x height pixels, best in cacheable memory */
    void *panel;                         /* height x width pixels */
    uint32_t picture_pitch, panel_pitch; /* bytes per row */
    uint32_t width, height;              /* of the picture */
};

/* Copy one rectangle of the picture, clipped to it. Both buffers and pitches must be multiples of 8 bytes.
 * The panel is only written, never read, with aligned accesses, so it can be mapped as device memory with gathering
 * (what XNU calls write-combined). Then nothing needs cleaning, and a "dsb" makes the pixels reach memory. With a
 * cacheable mapping the caller has to clean the lines instead. */
__attribute__((visibility("hidden"))) void rotate_rect(const struct rotation *r, uint32_t x, uint32_t y,
                                                       uint32_t width, uint32_t height);

#ifdef __cplusplus
}
#endif
#endif
