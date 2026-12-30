/* SPDX-License-Identifier: MIT
 *
 * See rotate.h. The panel is written in strips of 16 pixels, one 64-byte line of each panel row after the other, which
 * reads 16 rows of the picture side by side. */
#include "rotate.h"

#define STRIP 16u

typedef uint64_t __attribute__((may_alias)) two_pixels;

/* Two 64-bit stores in one, as wide as an access to device memory gets without the vector registers. */
static inline void store_pair(uint8_t *to, uint64_t a, uint64_t b) {
#if defined(__aarch64__) && !defined(ROTATE_PLAIN)
    __asm__ volatile("stp %0, %1, [%2]" ::"r"(a), "r"(b), "r"(to) : "memory");
#else
    ((volatile two_pixels *)to)[0] = a;
    ((volatile two_pixels *)to)[1] = b;
#endif
}

static void copy_pixels(const struct rotation *r, uint32_t x0, uint32_t x1, uint32_t column0,
                        uint32_t column1) {
    for (uint32_t x = x0; x < x1; ++x) {
        volatile uint32_t *const to =
            (volatile uint32_t *)((uint8_t *)r->panel + (uint64_t)x * r->panel_pitch);
        for (uint32_t c = column0; c < column1; ++c)
            to[c] = ((const uint32_t *)((const uint8_t *)r->picture +
                                        (uint64_t)(r->height - 1 - c) * r->picture_pitch))[x];
    }
}

/* Picture columns x0 to x1, both even, to panel columns column0 to column1, both multiples of 4. */
static void copy_strip(const struct rotation *r, uint32_t x0, uint32_t x1, uint32_t column0,
                       uint32_t column1) {
    const uint64_t pitch = r->picture_pitch, low = 0xffffffffu;
    const uint8_t *const first = (const uint8_t *)r->picture + (uint64_t)(r->height - 1 - column0) * pitch;
    for (uint32_t x = x0; x < x1; x += 2) {
        uint8_t *to = (uint8_t *)r->panel + (uint64_t)x * r->panel_pitch + column0 * 4;
        const uint8_t *from = first + x * 4;
        for (uint32_t c = column0; c < column1; c += 4, to += 16, from -= 4 * pitch) {
            const uint64_t p0 = *(const two_pixels *)from, p1 = *(const two_pixels *)(from - pitch);
            const uint64_t p2 = *(const two_pixels *)(from - 2 * pitch),
                           p3 = *(const two_pixels *)(from - 3 * pitch);
            store_pair(to, (p0 & low) | p1 << 32, (p2 & low) | p3 << 32);
            store_pair(to + r->panel_pitch, p0 >> 32 | (p1 & ~low), p2 >> 32 | (p3 & ~low));
        }
    }
}

void rotate_rect(const struct rotation *r, uint32_t x, uint32_t y, uint32_t width, uint32_t height) {
    if (x >= r->width || y >= r->height) return;
    if (width > r->width - x) width = r->width - x;
    if (height > r->height - y) height = r->height - y;
    if (!width || !height) return;
    const uint32_t x1 = x + width, even0 = (x + 1) & ~1u, even1 = x1 & ~1u;
    const uint32_t end = r->height - y; /* panel columns from r->height - y - height to here */
    for (uint32_t c = end - height; c < end;) {
        const uint32_t left = end - c, to_strip = STRIP - c % STRIP;
        const uint32_t n = left < to_strip ? left : to_strip;
        uint32_t c0 = (c + 3) & ~3u, c1 = (c + n) & ~3u;
        if (c0 >= c1 || even0 >= even1) {
            copy_pixels(r, x, x1, c, c + n);
        } else {
            copy_pixels(r, x, x1, c, c0);
            copy_pixels(r, x, even0, c0, c1);
            copy_strip(r, even0, even1, c0, c1);
            copy_pixels(r, even1, x1, c0, c1);
            copy_pixels(r, x, x1, c1, c + n);
        }
        c += n;
    }
}
