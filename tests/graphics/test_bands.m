/* SPDX-License-Identifier: MIT */
/* test_bands.m - a triangle drawn in bands by all cores is the same, byte for byte, as one drawn row by row; the direct
 * way into an RGBA16Float target gives the same as the general one; and so do whole runs of pixels (raster_runs.inc). */
#import <Foundation/Foundation.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "pixels.h"
#include "vblur_window.h"
#include "plugin/raster_pixels.inc"
#include "plugin/raster_effects.inc"
#include "plugin/raster_runs.inc"
#include "plugin/raster_glass.inc"
static int gRuns = 1; /* 0: pixel by pixel */
#define rv_run_can(R) (gRuns && rv_run_can(R))
#include "plugin/raster_triangle.inc"
static void rv_raster_tri(RvRaster *R, const RvVert *a, const RvVert *b, const RvVert *c) {
    const RvVert v[3] = {*a, *b, *c};
    assert(rv_raster_draw(R, v, NULL, 3, 0) == 1);
}

/* Pixel by pixel rounds to 8 bits after each step. In 480,000 draws (SEED=1 to 40) that was up to 8 apart, and up to 11 where a
 * factor multiplies the color by itself or by what is there. */
#define RUNS_MOST 8.0f
#define RUNS_MOST_FACTORS 12.0f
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
    assert(rv_narrow_blur_kind("narrow_blur_7_frag_lph") == RV_BLUR_NARROW + 7);
    assert(rv_narrow_blur_kind("narrow_blur_27_frag_lph") == RV_BLUR_NARROW + 27);
    assert(!rv_narrow_blur_kind("narrow_blur_15_compute"));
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

/* Runs of pixels against one pixel after the other: pictures of all kinds, masks, shapes, functions and ways to blend. The old way
 * rounds to 8 bits after each step, so a few steps of 255 between them are right. */
/* numbers of its own: the same draws in each run, others with SEED=n */
/* The upper corners of a layer of 12 x 12 at 8.5, 8.5 with continuous corners of radius 2, as a Mac's GPU covers them in half
 * floats (corner_shape w=12 h=12 r=2 x=8.5 y=8.5 n=256). They differ, as they lie otherwise in the squares of 2 x 2 pixels. */
static void small_corners(void) {
    static const float seen[2][3][4] = {{{0, 0.325f, 0.4734f, 0.4995f}, {0.325f, 0.8516f, 1, 1}, {0.4734f, 1, 1, 1}},   /* x 8 to 11 */
                                        {{0.4995f, 0.4773f, 0.2646f, 0}, {1, 1, 0.9585f, 0.3401f}, {1, 1, 1, 0.4724f}}}; /* x 17 to 20 */
    const float step = 1.0f / (2 * RV_CORNER_REACH);
    for (int right = 0; right < 2; ++right) {
        RvRaster R = {0};
        R.slope[0][0] = right ? step : -step, R.slope[0][3] = -step;
        R.first[0][0] = right ? 1 - 20 * step : 1 + 8 * step, R.first[0][1] = 1 + 8 * step;
        assert(rv_corner_small(step, step));
        for (int y = 0; y < 3; ++y)
            for (int x = 0; x < 4; ++x) {
                const float u = R.first[0][0] + R.slope[0][0] * (float)(x + (right ? 17 : 8)), v = 1 - step * (float)y;
                assert(__builtin_fabsf(rv_near_corner(&R, 0, u, v) - seen[right][y][x]) < 0.003f);
            }
    }
}

static uint32_t gChance = 1;
static int chance(void) {
    gChance ^= gChance << 13, gChance ^= gChance >> 17, gChance ^= gChance << 5;
    return (int)(gChance >> 1);
}
static float unit(void) { return (float)(chance() & 1023) / 1023.0f; }
static void runs(void) {
    if (getenv("SEED")) gChance = (uint32_t)atoi(getenv("SEED")) * 2654435761u | 1;
    enum { SIZE = 96, PICTURE = 64 };
    static uint8_t one[SIZE * SIZE * 8], all[SIZE * SIZE * 8], was[SIZE * SIZE * 8], pictures[2][PICTURE * PICTURE * 8];
    static const int formats[] = {80, 115, 10, 30, 70, 80, 80};
    static const int inputs[] = {RV_IN_SRC, RV_IN_XRG, RV_IN_ALP, RV_IN_RED, RV_IN_GRN, RV_IN_BLU, RV_IN_INV, RV_IN_AAA1, RV_IN_RRR1,
                                 RV_IN_RRRG, RV_IN_SAR, RV_IN_ARX, RV_IN_CIR, RV_IN_SQR, RV_IN_SUP, RV_IN_RRG, RV_IN_REF, RV_IN_WHT,
                                 RV_IN_BLK, RV_IN_ZERO, RV_IN_DST, RV_IN_UEC, RV_IN_UES};
    enum { INPUTS = sizeof(inputs) / sizeof(inputs[0]) };
    static const int functions[] = {RV_TF_LUMC, RV_TF_CM3, RV_TF_SDRN, RV_TF_MIX, RV_TF_GAIN, RV_TF_CMA, RV_TF_SPL, RV_TF_S1A, RV_TF_CM3NB};
    static const int stages[] = {RV_FS_QC, RV_FS_QC, RV_FS_QC, RV_FS_QC, RV_FS_TEX, RV_FS_TEX_ALPHA, RV_FS_TEX_MASK, RV_FS_SHADOW_ALPHA, RV_FS_BLUR};
    unsigned drawn[16] = {0}, changed = 0, wrong = 0, border = 0;
    float worst[16] = {0};
    for (int n = 0; n < 12000; ++n) {
        const int half = chance() % 3 != 0, bytes = half ? 8 : 4;
        for (int i = 0; i < SIZE * SIZE; ++i) {
            const uint32_t c = ((uint32_t)chance() << 1 ^ (uint32_t)chance()) | 0xff000000u;
            malum_write(was, (size_t)i, half ? 115 : 80, c);
        }
        RvRaster R = {.dstPitch = (size_t)(SIZE * bytes), .dstLen = (size_t)(SIZE * SIZE * bytes), .dstW = SIZE, .dstH = SIZE, .dstPf = half ? 115 : 80,
                      .clipX0 = chance() % 20, .clipY0 = chance() % 20, .clipX1 = SIZE - chance() % 20, .clipY1 = SIZE - chance() % 20};
        R.fs = stages[chance() % 9], R.qcOp = R.fs == RV_FS_QC ? 1 + chance() % 9 : 0, R.wmask = chance() % 6 ? 15 : chance() & 15;
        R.qcIn0 = inputs[chance() % INPUTS], R.qcIn1 = inputs[chance() % INPUTS];
        if (R.fs == RV_FS_QC && R.qcOp == RV_OP_IMG && chance() % 3) R.texFn = functions[chance() % 9];
        if (chance() % 5) R.blendOn = 1, R.sRGB = R.sA = 1, R.dRGB = R.dA = 5;
        if (chance() % 6 == 0) R.sRGB = chance() % 11, R.dRGB = chance() % 11, R.sA = chance() % 11, R.dA = chance() % 11, R.opRGB = chance() % 5, R.opA = chance() % 5;
        if (chance() % 8 == 0) R.plusD = 1;
        else if (chance() % 6 == 0) R.blendFn = chance() & 1 ? RV_BF_VCM : RV_BF_ADC;
        if (R.texFn || R.blendFn || R.plusD || R.qcOp == RV_OP_VCM || R.qcOp == RV_OP_BVC) /* these divide by alpha or subtract it: only colors that it has multiplied */
            for (int k = 0; k < 2; ++k) {
                int *in = k ? &R.qcIn1 : &R.qcIn0;
                if (*in == RV_IN_INV || *in == RV_IN_SAR || *in == RV_IN_ARX || *in == RV_IN_RRRG) *in = RV_IN_SRC;
            }
        /* the matrix divides its color by alpha, and 8 bits have little left of a low one: only pictures with a high one */
        if (R.qcOp == RV_OP_BVC && R.qcIn1 != RV_IN_XRG && R.qcIn1 != RV_IN_RRR1) R.qcIn1 = RV_IN_SRC;
        R.runs = R.needDst = 1, R.tfArgOk = 1, R.vcmValid = chance() % 8 != 0, R.bvcmValid = chance() % 8 != 0;
        for (int k = 0; k < 20; ++k)
            R.vcm[k] = (k % 5 == 0 && k < 16 ? .8f : 0) + (unit() - .5f) * .3f, R.bvcm[k] = (k % 5 == 0 && k < 16 ? .8f : 0) + (unit() - .5f) * .3f;
        if (chance() & 1) R.vcmP0 = .5f + unit() / 2, R.vcmP1 = chance() & 1;
        for (int k = 0; k < 12; ++k) R.tfArg[k] = R.texFn == RV_TF_MIX ? unit() : (k % 4 == 0 ? .7f : 0) + (unit() - .5f) * .4f;
        if (R.texFn == RV_TF_SDRN) R.tfArg[0] = chance() & 1 ? 1 : .4f + unit() / 2, R.tfArg[1] = chance() % 4 != 0;
        for (int k = 0; k < 2; ++k) {
            RvTex *t = k ? &R.t1 : &R.t0;
            *t = (RvTex){.base = pictures[k], .w = PICTURE, .h = PICTURE, .pf = (NSUInteger)formats[chance() % 7], .normalized = chance() & 1, .linear = chance() % 4 != 0};
            t->pitch = PICTURE * malum_bpp(t->pf), t->len = t->pitch * PICTURE;
            const int smooth = R.qcOp == RV_OP_BVC || (chance() & 1);
            for (int i = 0; i < PICTURE * PICTURE; ++i) {
                const int x = i % PICTURE, y = i / PICTURE;
                const uint32_t a = chance() % 3 == 0 && !smooth ? 0 : chance() & 1 && !smooth ? 255 : (uint32_t)(smooth ? 128 + x : 64 + chance() % 192);
                uint32_t c = a << 24;
                for (int j = 0; j < 3; ++j) c |= (smooth ? (uint32_t)(y * 2 + x) * a / 255 : (uint32_t)chance() % (a + 1)) << 8 * j;
                malum_write(pictures[k], (size_t)i, t->pf, c);
            }
            if (k ? R.fs == RV_FS_TEX_MASK || RV_IN_TEXTURED(R.qcIn1) : R.fs != RV_FS_QC || RV_IN_TEXTURED(R.qcIn0)) *(k ? &R.hasT1 : &R.hasT0) = 1;
            for (int j = 0; j < 12; ++j) R.stArg[k][j] = unit();
            if (RV_IN_UNEVEN(k ? R.qcIn1 : R.qcIn0)) /* sizes of corners that fit */
                for (int j = 4; j < 12; ++j) R.stArg[k][j] = .02f + .48f * R.stArg[k][j];
            if ((k ? R.qcIn1 : R.qcIn0) == RV_IN_RRG) R.stArg[k][5] = 1 + 5 * unit(), R.stArg[k][6] = unit(), R.stArg[k][4] = -.2f * unit();
        }
        if (R.fs == RV_FS_TEX_ALPHA) R.t0.alphaOnly = 1;
        if (R.hasT0 && R.fs == RV_FS_QC && chance() % 6 == 0) {
            const float w = R.t0.normalized ? 1 : PICTURE;
            R.gradient = RV_COORD_CLAMP, R.within[0] = R.within[1] = .1f * w, R.within[2] = R.within[3] = .8f * w;
        }
        if (R.fs == RV_FS_QC && (R.qcIn0 == RV_IN_CIR || R.qcIn0 == RV_IN_SUP) && chance() % 3 == 0) /* a corner of a mask */
            R.gradient = RV_COORD_CLAMP, R.within[0] = R.within[1] = -1;
        if (R.fs == RV_FS_BLUR) {
            R.t0.normalized = R.t0.linear = 1, R.t0.pf = chance() & 1 ? 80 : 115, R.t0.pitch = PICTURE * malum_bpp(R.t0.pf), R.t0.len = R.t0.pitch * PICTURE;
            for (int i = 0; i < PICTURE * PICTURE; ++i) malum_write(pictures[0], (size_t)i, R.t0.pf, 0xff000000u | (uint32_t)chance());
            R.blurTaps = 1 + chance() % 7, R.blurSym = chance() % 3, R.blurEdr = 1, R.blurDivA = chance() % 3 == 0;
            const int sides = R.blurSym == 2 ? 4 : R.blurSym == 1 ? 2 : 1;
            for (int k = 0; k < R.blurTaps; ++k) R.blurOff[2 * k] = (float)(chance() % 3) * .02f, R.blurOff[2 * k + 1] = (float)(chance() % 3) * .015f, R.blurW[k] = 1.0f / (float)(sides * R.blurTaps);
        }
        /* an upright rectangle; now and then its picture is turned */
        const int turned = chance() % 10 == 0, copies = chance() % 4 == 0, even = chance() & 1;
        const float x0 = (float)(chance() % 30) - 5, y0 = (float)(chance() % 30) - 5, wide = 20 + unit() * 80, high = 20 + unit() * 60;
        RvVert v[4];
        for (int k = 0; k < 4; ++k) {
            const int right = k & 1, down = k >> 1;
            float at[2][2];
            for (int j = 0; j < 2; ++j) {
                const int textured = j ? R.fs != RV_FS_QC || RV_IN_TEXTURED(R.qcIn1) : R.fs != RV_FS_QC || RV_IN_TEXTURED(R.qcIn0);
                const float size = textured ? (j ? R.t1.normalized : R.t0.normalized) ? 1 : PICTURE : 2.4f, off = textured ? 0 : -1.2f;
                at[j][0] = ((float)right * .9f + .03f) * size + off, at[j][1] = ((float)down * .8f + .1f) * size + off;
                if (textured && copies) at[j][0] = (2 + (float)right * wide) * size / PICTURE, at[j][1] = (3 + (float)down * high) * size / PICTURE;
                if (turned) at[j][0] += (float)down * .1f * size, at[j][1] += (float)right * .1f * size;
            }
            v[k] = (RvVert){x0 + (float)right * wide, y0 + (float)down * high, at[0][0], at[0][1], at[1][0], at[1][1], 1, 1, 1, 1};
            if (n & 1) v[k].a = even ? .7f : .4f + .5f * (float)right, v[k].r = v[k].a * .9f, v[k].g = v[k].a * .5f, v[k].b = v[k].a * (even ? .3f : .2f + .3f * (float)down);
        }
        memcpy(one, was, sizeof(was)), memcpy(all, was, sizeof(was));
        for (gRuns = 0; gRuns < 2; ++gRuns) {
            RvRaster S = R;
            S.dst = gRuns ? all : one;
            const RvVert six[6] = {v[0], v[1], v[2], v[2], v[1], v[3]};
            if (gRuns) assert(rv_run_can(&S));
            assert(rv_raster_draw(&S, six, NULL, 6, 0) == 2);
        }
        gRuns = 1;
        const int kind = R.fs == RV_FS_BLUR ? 0 : R.fs != RV_FS_QC ? 1 : R.texFn ? 2 : 2 + R.qcOp;
        const int over = !R.blendOn || R.blendFn || R.plusD || (R.sRGB == 1 && R.dRGB == 5 && R.sA == 1 && R.dA == 5 && !R.opRGB && !R.opA);
        const float limit = over ? RUNS_MOST : RUNS_MOST_FACTORS;
        float most = 0, was_there[2] = {0};
        int place = 0, many = 0;
        for (int i = 0; i < SIZE * SIZE; ++i)
            for (int c = 0; c < 4; ++c) {
                /* pixel by pixel ends at 1; a target of half floats doesn't in Metal, and neither do runs */
                const float a = half ? half_at(one + i * 8, c) : one[4 * i + c] / 255.0f, b = half ? __builtin_fminf(half_at(all + i * 8, c), 1) : all[4 * i + c] / 255.0f;
                const float d = 255 * __builtin_fabsf(a - b);
                assert(d == d);
                many += d > limit;
                if (d > most) most = d, place = i * 4 + c, was_there[0] = a, was_there[1] = b;
                changed += a != (half ? half_at(was + i * 8, c) : was[4 * i + c] / 255.0f);
            }
        /* without a filter, a place on the border of two texels is in either, at most along a row */
        if (most > limit && many <= (!(R.t0.linear && R.t1.linear) ? 48 : 0)) most = 0, ++border;
        ++drawn[kind], worst[kind] = most > worst[kind] ? most : worst[kind], wrong += most > limit;
        if (getenv("RUNS") && most > (float)atof(getenv("RUNS")))
            printf("%d: %.1f, %d values, first at %d,%d channel %d: %.4f %.4f, u %.5f v %.5f, %d op %d in %d %d fn %d blend %d %d,%d %d,%d op %d,%d fn %d plusD %d mask %d pf %d %d/%d %d/%d linear %d %d held %d turned %d copies %d even %d\n", n, most, many, place / 4 % SIZE, place / 4 / SIZE, place % 4, was_there[0], was_there[1],
                   v[0].u0 + ((float)(place / 4 % SIZE) + .5f - v[0].x) * (v[1].u0 - v[0].u0) / wide, v[0].v0 + ((float)(place / 4 / SIZE) + .5f - v[0].y) * (v[2].v0 - v[0].v0) / high,
                   R.fs, R.qcOp, R.qcIn0,
                   R.qcIn1, R.texFn, R.blendOn, R.sRGB, R.dRGB, R.sA, R.dA, R.opRGB, R.opA, R.blendFn, R.plusD, R.wmask, (int)R.dstPf, (int)R.t0.pf, R.t0.normalized, (int)R.t1.pf, R.t1.normalized, R.t0.linear,
                   R.t1.linear, R.gradient, turned, copies, !(n & 1) || even);
    }
    for (int k = 0; k < 12; ++k) if (getenv("RUNS")) printf("kind %d: %u draws, at most %.2f apart\n", k, drawn[k], worst[k]);
    if (getenv("RUNS")) printf("%u wrong, %u with places on a border\n", wrong, border);
    for (int k = 0; k < 12; ++k) assert(drawn[k] > 50);
    assert(!wrong && border <= 12);
    assert(changed > 1000000);
}

int main(void) {
    srand(1);
    if (getenv("RUNS")) return runs(), 0;
    runs();
    conversions();
    direct_spans();
    blur_names();
    mixed_filters();
    perspective();
    turned_edges();
    small_corners();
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
