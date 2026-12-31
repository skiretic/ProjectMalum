#pragma once
#include <arm_neon.h>
#include <stdint.h>
#include <string.h>
#include "../pixels.h"

/* Rows of a picture that go one to one into an RGBA16Float target, WindowServer's format on the MT6893. Going through 8 bits
 * per channel for each pixel, as the general code does, costs ten times as much and loses what is finer or brighter. */

typedef __fp16 rv_half4 __attribute__((ext_vector_type(4)));

/* malum_read and malum_write for RGBA16Float, all four channels at once and with the same result. */
static inline uint32_t rv_half_read(const uint8_t *from) {
    const float32x4_t v = vminnmq_f32(vmulq_n_f32(vcvt_f32_f16(vreinterpret_f16_u8(vld1_u8(from))), 255.0f),
                                      vdupq_n_f32(255.0f));
    const uint16x4_t c = vmovn_u32(vcvtaq_u32_f32(v)); /* below zero: 0 */
    const uint32_t rgba = vget_lane_u32(vreinterpret_u32_u8(vmovn_u16(vcombine_u16(c, c))), 0);
    return malum_swap_rb(rgba);
}

static inline void rv_half_write(uint8_t *to, uint32_t color) {
    const uint16x8_t c = vmovl_u8(vreinterpret_u8_u32(vdup_n_u32(malum_swap_rb(color))));
    const float32x4_t v = vdivq_f32(vcvtq_f32_u32(vmovl_u16(vget_low_u16(c))), vdupq_n_f32(255.0f));
    /* cut off after ten bits, as malum_byte_half does */
    const float32x4_t cut = vreinterpretq_f32_u32(vbicq_u32(vreinterpretq_u32_f32(v), vdupq_n_u32(0x1fffu)));
    vst1_u8(to, vreinterpret_u8_f16(vcvt_f16_f32(cut)));
}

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
    for (unsigned c = 0; c < 256; ++c)
        table[c] = malum_byte_half((uint8_t)c);
}

/* Eight pixels are turned at once if all of them are opaque, which most are; malum_byte_half cuts off, this rounds. */
static inline void rv_span_bgra_to_half(uint8_t *to, const uint8_t *from, int n, int over, uint32_t set,
                                        const uint16_t table[256]) {
    static const uint8_t order[16] = {2, 1, 0, 3, 6, 5, 4, 7, 10, 9, 8, 11, 14, 13, 12, 15}; /* red first */
    const uint8x16_t turn = vld1q_u8(order);
    const uint32x4_t with = vdupq_n_u32(set);
    const __fp16 unit = (__fp16)(1.0f / 255.0f);
    for (; n >= 8; n -= 8, to += 64, from += 32) {
        const uint8x16_t a = vreinterpretq_u8_u32(vorrq_u32(vreinterpretq_u32_u8(vld1q_u8(from)), with));
        const uint8x16_t b = vreinterpretq_u8_u32(vorrq_u32(vreinterpretq_u32_u8(vld1q_u8(from + 16)), with));
        const uint32x4_t least = vandq_u32(vreinterpretq_u32_u8(a), vreinterpretq_u32_u8(b));
        if (over && vminvq_u32(least) < 0xff000000u) {
            const uint32x4_t any = vorrq_u32(vreinterpretq_u32_u8(a), vreinterpretq_u32_u8(b));
            if (vmaxvq_u32(any) == 0u) continue;
            for (int k = 0; k < 4; ++k) {
                const uint8x16_t c = vqtbl1q_u8(k < 2 ? a : b, turn);
                const float16x8_t s = vmulq_n_f16(vcvtq_f16_u16(k & 1 ? vmovl_high_u8(c) : vmovl_u8(vget_low_u8(c))), unit);
                const float16x8_t d = vreinterpretq_f16_u8(vld1q_u8(to + 16 * k));
                const float16x8_t alpha = vcombine_f16(vdup_laneq_f16(s, 3), vdup_laneq_f16(s, 7));
                vst1q_u8(to + 16 * k, vreinterpretq_u8_f16(vaddq_f16(s, vfmsq_f16(d, d, alpha))));
            }
            continue;
        }
        const uint8x16_t c = vqtbl1q_u8(a, turn), d = vqtbl1q_u8(b, turn);
        vst1q_u8(to, vreinterpretq_u8_f16(vmulq_n_f16(vcvtq_f16_u16(vmovl_u8(vget_low_u8(c))), unit)));
        vst1q_u8(to + 16, vreinterpretq_u8_f16(vmulq_n_f16(vcvtq_f16_u16(vmovl_high_u8(c)), unit)));
        vst1q_u8(to + 32, vreinterpretq_u8_f16(vmulq_n_f16(vcvtq_f16_u16(vmovl_u8(vget_low_u8(d))), unit)));
        vst1q_u8(to + 48, vreinterpretq_u8_f16(vmulq_n_f16(vcvtq_f16_u16(vmovl_high_u8(d)), unit)));
    }
    for (int i = 0; i < n; ++i, to += 8, from += 4) {
        uint32_t c;
        memcpy(&c, from, 4);
        c |= set; /* 0xff000000: the picture has no alpha */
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

/* The same with a pixel's cover, 0 to 255, as the shapes of rv_qc_input have it */
static inline void rv_cover_half(uint8_t *to, rv_half4 s, uint32_t cover, int over) {
    s *= (__fp16)((float)cover * (1.0f / 255.0f));
    if (over) {
        rv_half4 d;
        memcpy(&d, to, 8);
        s = rv_half4_over(s, d);
    }
    memcpy(to, &s, 8);
}

/* "Over" for eight BGRA pixels, with rv_blend's rounding: s + (d * (255 - alpha of s) + 127) / 255 */
static inline uint8x8x4_t rv_over_bgra8(uint8x8x4_t s, uint8x8x4_t d) {
    const uint8x8_t keep = vmvn_u8(s.val[3]);
    for (int c = 0; c < 4; ++c) {
        const uint16x8_t v = vaddq_u16(vmull_u8(d.val[c], keep), vdupq_n_u16(127));
        /* v / 255 for every v below 65535 */
        s.val[c] = vqadd_u8(s.val[c], vshrn_n_u16(vaddq_u16(vsraq_n_u16(v, v, 8), vdupq_n_u16(1)), 8));
    }
    return s;
}
/* How many of the n pixels are done; the caller does the few that are left. */
static inline int rv_span_solid_over_bgra(uint32_t *to, uint32_t color, int n) {
    const uint8x8x4_t s = {{vdup_n_u8((uint8_t)color), vdup_n_u8((uint8_t)(color >> 8)),
                            vdup_n_u8((uint8_t)(color >> 16)), vdup_n_u8((uint8_t)(color >> 24))}};
    int i = 0;
    for (; i + 8 <= n; i += 8)
        vst4_u8((uint8_t *)(to + i), rv_over_bgra8(s, vld4_u8((const uint8_t *)(to + i))));
    return i;
}
static inline int rv_span_bgra_over_bgra(uint32_t *to, const uint32_t *from, int n) {
    int i = 0;
    for (; i + 8 <= n; i += 8)
        vst4_u8((uint8_t *)(to + i),
                rv_over_bgra8(vld4_u8((const uint8_t *)(from + i)), vld4_u8((const uint8_t *)(to + i))));
    return i;
}
