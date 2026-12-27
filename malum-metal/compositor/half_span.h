#pragma once
#include <stdint.h>
#include <string.h>
#include "../pixels.h"

/* Rows of a picture that go one to one into an RGBA16Float target, WindowServer's format on the MT6893. Going through 8 bits
 * per channel for each pixel, as the general code does, costs ten times as much and loses what is finer or brighter. */

typedef __fp16 rv_half4 __attribute__((ext_vector_type(4)));

static inline rv_half4 rv_half4_of_bgra(uint32_t c, const uint16_t table[256]) {
    const uint64_t bits = (uint64_t)table[c >> 16 & 255u] | (uint64_t)table[c >> 8 & 255u] << 16 |
                          (uint64_t)table[c & 255u] << 32 | (uint64_t)table[c >> 24] << 48;
    rv_half4 v;
    memcpy(&v, &bits, sizeof(v));
    return v;
}

/* The source colours are multiplied by their alpha. */
static inline rv_half4 rv_half4_over(rv_half4 s, rv_half4 d) {
    return s + d * ((__fp16)1 - s.w);
}

static inline void rv_half_table(uint16_t table[256]) {
    for (unsigned c = 0; c < 256; ++c) table[c] = malum_byte_half((uint8_t)c);
}

static inline void rv_span_bgra_to_half(uint8_t *to, const uint8_t *from, int n, int over, const uint16_t table[256]) {
    for (int i = 0; i < n; ++i, to += 8, from += 4) {
        uint32_t c;
        memcpy(&c, from, 4);
        if (over && c == 0u) continue;
        rv_half4 v = rv_half4_of_bgra(c, table);
        if (over && c >> 24 != 255u) {
            rv_half4 d;
            memcpy(&d, to, 8);
            v = rv_half4_over(v, d);
        }
        memcpy(to, &v, 8);
    }
}

static inline void rv_span_half_to_half(uint8_t *to, const uint8_t *from, int n, int over) {
    if (!over) {
        memcpy(to, from, (size_t)n * 8u);
        return;
    }
    for (int i = 0; i < n; ++i, to += 8, from += 8) {
        uint64_t bits;
        memcpy(&bits, from, 8);
        if (bits == 0u) continue;
        if (bits >> 48 != 0x3C00u) { /* alpha is not 1 */
            rv_half4 s, d;
            memcpy(&s, from, 8);
            memcpy(&d, to, 8);
            s = rv_half4_over(s, d);
            memcpy(to, &s, 8);
        } else {
            memcpy(to, &bits, 8);
        }
    }
}

static inline void rv_span_solid_over_half(uint8_t *to, rv_half4 s, int n) {
    const rv_half4 keep = (__fp16)1 - s.w;
    for (int i = 0; i < n; ++i, to += 8) {
        rv_half4 d;
        memcpy(&d, to, 8);
        d = s + d * keep;
        memcpy(to, &d, 8);
    }
}
