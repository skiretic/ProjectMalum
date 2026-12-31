/* SPDX-License-Identifier: MIT */
/* test_bands.m - a triangle drawn in bands by all cores is the same, byte for byte, as one drawn row by row; and the direct
 * way into an RGBA16Float target gives the same as the general one. */
#import <Foundation/Foundation.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "pixels.h"
#include "vblur_window.h"
#include "plugin/raster_pixels.inc"
#include "plugin/raster_effects.inc"
#include "plugin/raster_glass.inc"
#include "plugin/raster_triangle.inc"

enum { kW = 640, kH = 400, kTex = 256 };
static uint8_t gA[kW * kH * 8], gB[kW * kH * 8], gBefore[kW * kH * 8], gTex[kTex * kTex * 4];

static float at(int span) {
    return (float)(rand() % (span * 16)) / 8.0f - (float)span / 2.0f; /* also outside the picture */
}

static float half_at(const uint8_t *p, int c) {
    __fp16 v;
    memcpy(&v, p + 2 * c, 2);
    return v;
}

/* Reading and writing a pixel of RGBA16Float: for every value the same as malum_read and malum_write. */
static void conversions(void) {
    for (unsigned h = 0; h < 65536; ++h) {
        if ((h & 0x7fffu) > 0x7c00u && h >> 15) continue; /* a negative "not a number" */
        const uint16_t v[4] = {(uint16_t)h, 0x3c00, (uint16_t)(h ^ 1), 0x3800};
        if ((v[2] & 0x7fffu) > 0x7c00u && v[2] >> 15) continue;
        assert(rv_half_read((const uint8_t *)v) == malum_read((const uint8_t *)v, 0, 115));
    }
    for (uint32_t c = 0; c < 256; ++c) {
        const uint32_t colour = c | (255 - c) << 8 | (c ^ 0x55) << 16 | c << 24;
        uint8_t a[8], b[8];
        rv_half_write(a, colour);
        malum_write(b, 0, 115, colour);
        assert(!memcmp(a, b, 8));
    }
}

/* The direct way into an RGBA16Float target gives what the general one gives, but for the rounding to 8 bits. */
static void direct_spans(void) {
    static __fp16 picture[64 * 64 * 4];
    static uint32_t bytes[64 * 64];
    for (int i = 0; i < 64 * 64; ++i) {
        const int kind = rand() % 4, alpha = kind == 0 ? 0 : kind == 1 ? 255 : rand() & 255;
        uint32_t c = (uint32_t)alpha << 24;
        for (int k = 0; k < 3; ++k) c |= (uint32_t)(rand() % (alpha + 1)) << 8 * k;
        bytes[i] = c;
        picture[4 * i] = (c >> 16 & 255) / 255.0f, picture[4 * i + 1] = (c >> 8 & 255) / 255.0f;
        picture[4 * i + 2] = (c & 255) / 255.0f, picture[4 * i + 3] = (c >> 24) / 255.0f;
    }
    int moved = 0;
    for (int n = 0; n < 600; ++n) {
        const int wide = n & 1, over = n >> 1 & 1, solid = n % 5 == 4, opaque = !wide && n % 11 == 3;
        for (int i = 0; i < 64 * 64 * 4; ++i) {
            const __fp16 v = i % 4 == 3 ? 1 : (rand() & 255) / 255.0f;
            memcpy(gBefore + 2 * i, &v, 2);
        }
        memcpy(gA, gBefore, 64 * 64 * 8);
        RvRaster R = {.dst = gA, .dstPitch = 64 * 8, .dstLen = 64 * 64 * 8, .dstW = 64, .dstH = 64, .dstPf = 115, .clipX1 = 64,
                      .clipY1 = 64, .wmask = 15, .blendOn = over, .sRGB = 1, .dRGB = 5, .sA = 1, .dA = 5, .hasT0 = !solid};
        R.fs = solid ? RV_FS_COLOR : n % 3 ? RV_FS_TEX : RV_FS_QC, R.qcOp = RV_OP_IMG, R.qcIn0 = opaque ? RV_IN_XRG : RV_IN_SRC;
        if (opaque && !solid) R.fs = RV_FS_QC;
        R.t0 = (RvTex){.base = wide ? (const uint8_t *)picture : (const uint8_t *)bytes, .pitch = wide ? 512 : 256,
                       .len = wide ? sizeof(picture) : sizeof(bytes), .w = 64, .h = 64, .pf = wide ? 115 : 80,
                       .normalized = n >> 2 & 1, .linear = n >> 3 & 1};
        /* now and then half a texel off: then it must be filtered, not copied */
        const int dx = rand() % 20, dy = rand() % 20;
        const float off = n % 7 == 6 ? 0.5f : 0, unit = R.t0.normalized ? 64.0f : 1.0f, colour = solid ? 0.25f : 1.0f;
        RvVert v[4];
        for (int k = 0; k < 4; ++k) {
            const float x = k & 1 ? 40 : 0, y = k & 2 ? 40 : 0;
            v[k] = (RvVert){x + dx, y + dy, (x + 3 + off) / unit, (y + 5) / unit, 0, 0, colour, colour, colour, solid ? 0.5f : 1};
        }
        rv_raster_tri(&R, &v[0], &v[1], &v[2]);
        rv_raster_tri(&R, &v[2], &v[1], &v[3]);
        assert(R.pixels == 1600);
        for (int y = 0; y < 64; ++y)
            for (int x = 0; x < 64; ++x) {
                const uint8_t *got = gA + (y * 64 + x) * 8, *was = gBefore + (y * 64 + x) * 8;
                uint32_t want = malum_read(was, 0, 115);
                if (x >= dx && x < dx + 40 && y >= dy && y < dy + 40) {
                    const float u = (x - dx + 3.5f + off) / unit, w = (y - dy + 5.5f) / unit;
                    const uint32_t s = solid ? rv_color_bgra(0.25f, 0.25f, 0.25f, 0.5f) : rv_sample(&R.t0, u, w) | (opaque ? 0xff000000u : 0);
                    want = rv_blend(&R, s, want);
                    moved += memcmp(got, was, 8) != 0;
                }
                for (int c = 0; c < 4; ++c) {
                    const float w = (want >> (c == 3 ? 24 : 16 - 8 * c) & 255) / 255.0f, d = half_at(got, c) - w;
                    assert(d < 2.1f / 255 && d > -2.1f / 255);
                }
            }
    }
    assert(moved > 100000);
}

/* A sampler that enlarges with "nearest" and shrinks with "linear", and the other way round. */
static void mixed_filters(void) {
    static uint32_t two[2] = {0xff000000u, 0xffffffffu}, to[16];
    for (int kind = 1; kind <= 2; ++kind)
        for (int wide = 0; wide < 2; ++wide) {
            RvRaster R = {.dst = (uint8_t *)to, .dstPitch = 64, .dstLen = 64, .dstW = 16, .dstH = 1, .dstPf = 80, .clipX1 = 16,
                          .clipY1 = 1, .wmask = 15, .fs = RV_FS_TEX, .hasT0 = 1};
            R.t0 = (RvTex){.base = (const uint8_t *)two, .pitch = 8, .len = 8, .w = 2, .h = 1, .pf = 80, .normalized = 1, .linear = 1,
                           .nearest = kind};
            const float x = wide ? 16 : 1.5f; /* pixels for two texels */
            const RvVert a = {0, 0, 0, 0, 0, 0, 1, 1, 1, 1}, b = {2 * x, 0, 2, 0, 0, 0, 1, 1, 1, 1}, c = {0, 2, 0, 0, 0, 0, 1, 1, 1, 1};
            memset(to, 0, sizeof(to));
            rv_raster_tri(&R, &a, &b, &c);
            const uint32_t between = wide ? to[7] & 255 : to[0] & 255; /* 0 without a filter */
            assert((between == 0) == (wide == (kind == 1)));
            assert(R.t0.linear == 1); /* for the next triangle */
        }
}

static void blur_names(void) {
    assert(rv_narrow_blur_kind("narrow_blur_7_frag_lph") == RV_BLUR_PAIRS + 2);
    assert(rv_narrow_blur_kind("narrow_blur_15_frag_lph") == RV_BLUR_PAIRS + 4);
    assert(rv_narrow_blur_kind("narrow_blur_27_frag_lph") == RV_BLUR_PAIRS + 7);
    assert(!rv_narrow_blur_kind("narrow_blur_15_compute") && !rv_narrow_blur_kind("narrow_blur_31_frag_lph"));
    assert(!rv_narrow_blur_kind("narrow_blur__frag_lph") && !rv_narrow_blur_kind("downsample_4_frag_lph"));
}

/* A rectangle in perspective: each pixel shows the place that a line from the eye through it meets, and the diagonal between
 * its two triangles is not seen. */
static void perspective(void) {
    static uint32_t picture[256 * 256], to[200 * 200];
    for (int i = 0; i < 256 * 256; ++i) picture[i] = 0xff000000u | (uint32_t)(i % 256) << 16 | (uint32_t)(i / 256) << 8;
    RvRaster R = {.dst = (uint8_t *)to, .dstPitch = 800, .dstLen = sizeof(to), .dstW = 200, .dstH = 200, .dstPf = 80, .clipX1 = 200,
                  .clipY1 = 200, .wmask = 15, .fs = RV_FS_TEX, .hasT0 = 1};
    R.t0 = (RvTex){.base = (const uint8_t *)picture, .pitch = 1024, .len = sizeof(picture), .w = 256, .h = 256, .pf = 80, .normalized = 1};
    for (int coloured = 0; coloured < 2; ++coloured) {
        RvVert v[4];
        for (int k = 0; k < 4; ++k) { /* turned about the vertical: x from -1 to 1 is 1 + x / 2 away */
            const float x = k & 1 ? 1 : -1, y = k & 2 ? 1 : -1, w = 1 + x / 2;
            v[k] = (RvVert){100 + 45 * x / w, 100 + 45 * y / w, k & 1, k >> 1, 0, 0, 1, 1, 1, 1, w};
            if (coloured) v[k].r = (float)(k & 1), v[k].g = (float)(k >> 1), v[k].b = 0;
        }
        if (coloured) R.fs = RV_FS_COLOR;
        memset(to, 0, sizeof(to));
        rv_raster_tri(&R, &v[0], &v[1], &v[2]);
        rv_raster_tri(&R, &v[2], &v[1], &v[3]);
        int seen = 0;
        for (int i = 0; i < 200 * 200; ++i) {
            if (!to[i]) continue;
            const float X = (i % 200 + .5f - 100) / 45, x = X / (1 - X / 2), y = (i / 200 + .5f - 100) / 45 * (1 + x / 2);
            const float r = (x + 1) * 128 - (float)(to[i] >> 16 & 255), g = (y + 1) * 128 - (float)(to[i] >> 8 & 255);
            assert(r > -1.1f && r < 2.1f && g > -1.1f && g < 2.1f);
            ++seen;
        }
        assert(seen > 10000);
    }
}

/* The edge of a square that is turned by 45 degrees is as wide as Metal's fwidth, |du/dx| + |du/dy|. */
static void turned_edges(void) {
    static uint32_t to[64 * 64];
    RvRaster R = {.dst = (uint8_t *)to, .dstPitch = 256, .dstLen = sizeof(to), .dstW = 64, .dstH = 64, .dstPf = 80, .clipX1 = 64,
                  .clipY1 = 64, .wmask = 15, .fs = RV_FS_QC, .qcOp = RV_OP_IMG, .qcIn0 = RV_IN_SQR};
    /* u = (x + y - 0.5) / 40, so 39.5 / 40 at the middle of pixel 20, 19: a quarter of a step inside */
    const RvVert a = {0, 0, -0.5f / 40, 0, 0, 0, 1, 1, 1, 1}, b = {64, 0, 63.5f / 40, 0, 0, 0, 1, 1, 1, 1}, c = {0, 64, 63.5f / 40, 0, 0, 0, 1, 1, 1, 1};
    rv_raster_tri(&R, &a, &b, &c);
    const int got = (int)(to[19 * 64 + 20] & 255);
    assert(got >= 190 && got <= 192);
}

/* Eight pixels at once give what rv_blend gives for one, also if a colour is brighter than its alpha allows. */
static void over_in_eights(void) {
    static uint32_t from[1024], was[1024], one[1024], all[1024];
    RvRaster R = {.blendOn = 1, .sRGB = 1, .dRGB = 5, .sA = 1, .dA = 5};
    for (int n = 0; n < 300; ++n) {
        for (int i = 0; i < 1024; ++i) from[i] = (uint32_t)rand() * 2u ^ (uint32_t)rand(), was[i] = (uint32_t)rand() * 2u ^ (uint32_t)rand();
        const int count = rand() % 1024;
        memcpy(one, was, sizeof(was)), memcpy(all, was, sizeof(was));
        for (int i = 0; i < count; ++i) one[i] = rv_blend(&R, from[i], was[i]);
        for (int i = rv_span_bgra_over_bgra(all, from, count); i < count; ++i) all[i] = rv_blend(&R, from[i], was[i]);
        assert(!memcmp(one, all, sizeof(one)));
        memcpy(one, was, sizeof(was)), memcpy(all, was, sizeof(was));
        for (int i = 0; i < count; ++i) one[i] = rv_blend(&R, from[0], was[i]);
        for (int i = rv_span_solid_over_bgra(all, from[0], count); i < count; ++i) all[i] = rv_blend(&R, from[0], was[i]);
        assert(!memcmp(one, all, sizeof(one)));
    }
}

int main(void) {
    srand(1);
    conversions();
    direct_spans();
    blur_names();
    mixed_filters();
    perspective();
    turned_edges();
    over_in_eights();
    for (size_t i = 0; i < sizeof(gTex); ++i) gTex[i] = (uint8_t)rand();
    unsigned large = 0;
    for (int n = 0; n < 400; ++n) {
        const int half = n & 1, bytes = half ? 8 : 4;
        for (int i = 0; i < kW * kH; ++i) {
            if (half) {
                const __fp16 p[4] = {(rand() & 255) / 255.0f, (rand() & 255) / 255.0f, (rand() & 255) / 255.0f, 1};
                memcpy(gBefore + i * 8, p, 8);
            } else {
                const uint32_t p = (uint32_t)rand() | 0xff000000u;
                memcpy(gBefore + i * 4, &p, 4);
            }
        }
        RvRaster R;
        memset(&R, 0, sizeof(R));
        R.dstPitch = (size_t)(kW * bytes), R.dstLen = (size_t)(kW * kH * bytes), R.dstW = kW, R.dstH = kH;
        R.dstPf = half ? 115 : 80;
        R.clipX0 = rand() % 100, R.clipY0 = rand() % 100, R.clipX1 = kW - rand() % 100, R.clipY1 = kH - rand() % 100;
        R.fs = n % 3 ? RV_FS_TEX : RV_FS_COLOR, R.wmask = 15;
        R.blendOn = (n >> 2) & 1, R.sRGB = 1, R.dRGB = 5, R.sA = 1, R.dA = 5; /* over */
        R.hasT0 = 1;
        R.t0 = (RvTex){.base = gTex, .pitch = kTex * 4, .len = sizeof(gTex), .w = kTex, .h = kTex, .pf = 80, .normalized = 1,
                       .linear = (n >> 3) & 1};
        RvVert v[3];
        for (int k = 0; k < 3; ++k)
            v[k] = (RvVert){at(kW), at(kH), (rand() & 255) / 255.0f, (rand() & 255) / 255.0f, 0, 0,
                            0.5f, 0.5f, 0.5f, 0.5f + (n & 16 ? 0.0f : 0.1f * k)};
        memcpy(gA, gBefore, sizeof(gA));
        memcpy(gB, gBefore, sizeof(gB));
        RvRaster one = R, all = R;
        one.dst = gA, all.dst = gB;
        rv_raster_rows(&one, &v[0], &v[1], &v[2], one.clipY0, one.clipY1);
        rv_raster_tri(&all, &v[0], &v[1], &v[2]);
        assert(one.pixels == all.pixels);
        assert(!memcmp(gA, gB, sizeof(gA)));
        large += all.pixels > 20000;
    }
    assert(large > 50); /* enough of them were drawn in bands */
    /* a picture that is read while it is drawn stays with one core */
    RvRaster R = {.dst = gA, .dstLen = sizeof(gA)};
    const RvTex inside = {.base = gA + 100, .len = 50}, outside = {.base = gB, .len = sizeof(gB)};
    assert(rv_reads_target(&R, &inside, 1) && !rv_reads_target(&R, &inside, 0) && !rv_reads_target(&R, &outside, 1));
    puts("PASS triangles in bands, direct spans, perspective, turned edges and filters");
    return 0;
}
