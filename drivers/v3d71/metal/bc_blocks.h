// SPDX-License-Identifier: MIT
#pragma once
/* BC1 to BC5 blocks to texels, on the CPU: for the textures of OpenGL programs (textures.inc). Written from the format's
 * description in the Khronos Data Format Specification. */
#include <stdint.h>
#include <string.h>

/* The MTLPixelFormat that holds the texels of a block format, 0: not one of these. */
static inline unsigned malum_bc_texels(size_t format) {
    switch (format) {
    case 130: /* BC1, BC2, BC3 */
    case 132:
    case 134:
        return 70; /* RGBA8Unorm */
    case 131:
    case 133:
    case 135:
        return 71;
    case 140:
        return 10; /* BC4: R8Unorm */
    case 141:
        return 12;
    case 142:
        return 30; /* BC5: RG8Unorm */
    case 143:
        return 32;
    }
    return 0;
}
static inline size_t malum_bc_bytes(size_t format) {
    return format == 130 || format == 131 || format == 140 || format == 141 ? 8 : 16;
}

/* 'four': also if the first color is not the larger one, which in BC1 means three colors and a hole */
static inline void malum_bc_colors(const uint8_t *b, int four, uint8_t out[16][4]) {
    const unsigned c[2] = {b[0] | b[1] << 8, b[2] | b[3] << 8};
    int p[4][4] = {{0}};
    for (int i = 0; i < 2; i++) {
        const int r = c[i] >> 11, g = c[i] >> 5 & 63, l = c[i] & 31;
        p[i][0] = r << 3 | r >> 2, p[i][1] = g << 2 | g >> 4, p[i][2] = l << 3 | l >> 2, p[i][3] = 255;
    }
    four = four || c[0] > c[1];
    for (int k = 0; k < 3; k++) {
        p[2][k] = four ? (2 * p[0][k] + p[1][k]) / 3 : (p[0][k] + p[1][k]) / 2;
        p[3][k] = four ? (p[0][k] + 2 * p[1][k]) / 3 : 0;
    }
    p[2][3] = 255, p[3][3] = four ? 255 : 0;
    for (int i = 0; i < 16; i++)
        for (int k = 0; k < 4; k++)
            out[i][k] = (uint8_t)p[b[4 + i / 4] >> 2 * (i % 4) & 3][k];
}
/* one channel, as BC3 has its alpha and BC4 and BC5 have all */
static inline void malum_bc_channel(const uint8_t *b, int is_signed, uint8_t *out, size_t step) {
    int p[8], low = is_signed ? -127 : 0, high = is_signed ? 127 : 255;
    for (int i = 0; i < 2; i++) {
        p[i] = is_signed ? (int8_t)b[i] : b[i];
        if (p[i] < low) p[i] = low;
    }
    const int eight = p[0] > p[1], n = eight ? 7 : 5;
    for (int i = 1; i < n; i++) {
        const int v = (n - i) * p[0] + i * p[1];
        p[i + 1] = v / n;
    }
    if (!eight) p[6] = low, p[7] = high;
    uint64_t bits = 0;
    for (int i = 0; i < 6; i++)
        bits |= (uint64_t)b[2 + i] << 8 * i;
    for (int i = 0; i < 16; i++)
        out[i * step] = (uint8_t)p[bits >> 3 * i & 7];
}
/* 'width' x 'height' texels from 'from', whose rows of blocks are 'from_row' bytes apart */
static inline void malum_bc_decode(size_t format, const uint8_t *from, size_t from_row, size_t width,
                                   size_t height, uint8_t *to, size_t to_row) {
    const size_t bytes = malum_bc_bytes(format), texel = format < 140 ? 4 : format < 142 ? 1 : 2;
    const int is_signed = format == 141 || format == 143;
    for (size_t y = 0; y < height; y += 4)
        for (size_t x = 0; x < width; x += 4) {
            const uint8_t *b = from + y / 4 * from_row + x / 4 * bytes;
            uint8_t t[16][4] = {{0}}, flat[32];
            const uint8_t *all = &t[0][0];
            if (format < 140) {
                malum_bc_colors(bytes == 8 ? b : b + 8, bytes != 8, t);
                if (format == 132 || format == 133)
                    for (int i = 0; i < 16; i++)
                        t[i][3] = (uint8_t)((b[i / 2] >> 4 * (i & 1) & 15) * 17);
                else if (bytes == 16)
                    malum_bc_channel(b, 0, &t[0][3], 4);
            } else {
                malum_bc_channel(b, is_signed, flat, texel);
                if (texel == 2) malum_bc_channel(b + 8, is_signed, flat + 1, 2);
                all = flat;
            }
            for (size_t k = 0; k < 4 && y + k < height; k++)
                memcpy(to + (y + k) * to_row + x * texel, all + 4 * k * texel,
                       (width - x < 4 ? width - x : 4) * texel);
        }
}
