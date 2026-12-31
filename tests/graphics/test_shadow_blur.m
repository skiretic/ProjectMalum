/* SPDX-License-Identifier: MIT */
/* test_shadow_blur.m - the pass that blurs a layer's shadow. Without an argument: a run of pixels (rv_run_blur) gives the same as
 * single ones (rv_narrow_blur_pixel), also beside the picture. With "-": against what a Mac's GPU drew, a line for each pass from
 * tests/g77/shadow_passes.py; for comparison also the sum in floats, with places as they are and in 256 steps from texel to texel. */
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

static int apart(uint32_t a, uint32_t b) {
    int most = 0;
    for (int c = 0; c < 32; c += 8) most = MAX(most, abs((int)(a >> c & 255) - (int)(b >> c & 255)));
    return most;
}
/* n pixels of a row; returns whether it was done as a run */
static int row(const RvRaster *R, float u, float v, float du, int n, uint32_t *to) {
    RvRun run;
    const RvStage s = {.u = u, .v = v, .du = du};
    uint32_t all[RV_RUN];
    if (!rv_run_blur(R, &s, n, &run)) return 0;
    for (int i = 0; i < (n + 7) / 8; i++) rv_px_store((uint8_t *)(all + i * 8), 0, &run.p[i]);
    memcpy(to, all, (size_t)n * 4);
    return 1;
}
static void synthetic(void) {
    int most = 0;
    unsigned pixels = 0;
    for (int k = 0; k < 3000; k++) {
        const int w = 1 + rand() % 90, h = 1 + rand() % 60, wide = k & 1, across = k >> 1 & 1, N = 7 + 4 * (rand() % 7), n = 1 + rand() % RV_RUN;
        const size_t size = wide ? 8 : 4, length = (size_t)(w * h) * size;
        uint8_t *px = malloc(length); /* no byte more, for the sanitizer */
        for (int i = 0; i < w * h; i++) malum_write(px, (size_t)i, wide ? 115 : 80, (uint32_t)rand() << 1 ^ (uint32_t)rand());
        struct { float at[8][2]; __fp16 weight[8]; } b = {0};
        const int count = (N + 1) / 4;
        for (int i = 0; i < 8; i++) b.at[i][!across] = (2 * i + .7f * (rand() % 100) / 100) / (float)(across ? w : h), b.weight[i] = .5f / count;
        RvRaster R = {.fs = RV_FS_BLUR, .hasT0 = 1, .blurNarrow = N, .blurBytes = (const uint8_t *)&b, .blurLength = sizeof(b), .blurEdr = k % 5 ? 1 : 2};
        R.t0 = (RvTex){.base = px, .pitch = (size_t)w * size, .len = length, .w = w, .h = h, .pf = wide ? 115 : 80, .normalized = 1, .linear = 1};
        const int x = rand() % (w + 60) - 30, y = rand() % (h + 60) - 30;
        const float u = ((float)x + .5f) / (float)w, v = ((float)y + .5f) / (float)h, du = 1.0f / (float)w;
        uint32_t to[RV_RUN];
        assert(row(&R, u, v, du, n, to));
        for (int i = 0; i < n; i++) most = MAX(most, apart(to[i], rv_blur_pixel(&R, u + du * (float)i, v))), pixels++;
        free(px);
    }
    printf("%u pixels, a run and single pixels at most %d apart\n", pixels, most);
    assert(most <= 1);
}
/* a texel, at most the edge's, as red, green, blue, alpha from 0 to 255 */
static void texel(const RvTex *t, int x, int y, float o[4]) {
    x = MAX(0, MIN(t->w - 1, x)), y = MAX(0, MIN(t->h - 1, y));
    const uint8_t *p = t->base + (size_t)y * t->pitch + (size_t)x * (t->pf == 115 ? 8 : 4);
    for (int c = 0; c < 4; c++) {
        __fp16 v;
        if (t->pf == 115) memcpy(&v, p + 2 * c, 2), o[c] = 255 * (float)v;
        else o[c] = p[c == 3 ? 3 : 2 - c];
    }
}
/* the largest difference of a sum in floats, before it is rounded */
static float exact(const RvRaster *R, float u, float v, int steps, const float seen[4]) {
    RvShadowTaps taps;
    rv_shadow_taps(R, &taps);
    const RvTex *t = &R->t0;
    float sum[4] = {0}, most = 0;
    for (int i = 0; i < 2 * taps.count; i++) {
        const float side = i & 1 ? -1 : 1, x = (u + side * taps.at[i / 2][0]) * (float)t->w - .5f, y = (v + side * taps.at[i / 2][1]) * (float)t->h - .5f;
        float fx = x - floorf(x), fy = y - floorf(y);
        if (steps) fx = roundf(fx * 256) / 256, fy = roundf(fy * 256) / 256;
        for (int k = 0; k < 4; k++) {
            float c[4];
            texel(t, (int)floorf(x) + (k & 1), (int)floorf(y) + (k >> 1), c);
            for (int j = 0; j < 4; j++) sum[j] += taps.weight[i / 2] * (k & 1 ? fx : 1 - fx) * (k & 2 ? fy : 1 - fy) * c[j];
        }
    }
    for (int j = 0; j < 4; j++) most = MAX(most, fabsf(MIN(255, sum[j] * (j < 3 ? R->blurEdr : 1)) - MIN(255, seen[j])));
    return most;
}
static int against_a_mac(void) {
    static char line[4096], hex[256], from[1024], drawn[1024];
    int bad = 0, passes = 0;
    while (fgets(line, sizeof(line), stdin)) {
        int N, w, h, W, H, x0, y0, x1, y1;
        float edr, left, top;
        assert(sscanf(line, "%d %f %d %d %d %d %f %f %d %d %d %d %255s %1023[^\t] %1023[^\n]", &N, &edr, &w, &h, &W, &H, &left, &top, &x0, &y0, &x1, &y1, hex, from, drawn) == 15);
        uint8_t bytes[80];
        for (int i = 0; i < 80; i++) { unsigned b; sscanf(hex + 2 * i, "%2x", &b), bytes[i] = (uint8_t)b; }
        NSData *a = [NSData dataWithContentsOfFile:@(from)], *b = [NSData dataWithContentsOfFile:@(drawn)];
        const int half = strstr(from, "format115") != NULL;
        const size_t size = half ? 8 : 4;
        assert(a.length == (size_t)(w * h) * size && b.length == (size_t)(W * H) * size);
        RvRaster R = {.fs = RV_FS_BLUR, .hasT0 = 1, .blurNarrow = N, .blurBytes = bytes, .blurLength = 80, .blurEdr = edr};
        R.t0 = (RvTex){.base = a.bytes, .pitch = (size_t)w * size, .len = a.length, .w = w, .h = h, .pf = half ? 115 : 80, .normalized = 1, .linear = 1};
        int most[2] = {0}, off = 0, runs = 1, highest = 0;
        float sums[2] = {0};
        for (int y = y0; y < y1; y++) for (int x = x0; x < x1; x += RV_RUN) {
            const float u = ((float)x + left + .5f) / (float)w, v = ((float)y + top + .5f) / (float)h, du = 1.0f / (float)w;
            const int n = MIN(RV_RUN, x1 - x);
            uint32_t to[RV_RUN];
            runs &= row(&R, u, v, du, n, to);
            for (int i = 0; i < n; i++) {
                float exactly[4];
                texel(&(RvTex){.base = b.bytes, .pitch = (size_t)W * size, .w = W, .h = H, .pf = half ? 115 : 80}, x + i, y, exactly);
                const uint32_t seen = rv_pack_f4(exactly[2] / 255, exactly[1] / 255, exactly[0] / 255, exactly[3] / 255), one = rv_narrow_blur_pixel(&R, u + du * (float)i, v);
                most[0] = MAX(most[0], apart(one, seen)), off += one != seen, highest = MAX(highest, (int)(seen >> 24));
                if (runs) most[1] = MAX(most[1], apart(to[i], seen));
                for (int k = 0; k < 2; k++) sums[k] = MAX(sums[k], exact(&R, u + du * (float)i, v, k, exactly));
            }
        }
        printf("%s: %s N %d edr %g, %d pixels, alpha to %d: single %d, %d unlike; run %d%s; sum in floats %.3f, in 256 steps %.3f\n", strstr(from, "shadows-") ?: from, half ? "half floats," : "8 bits,", N, edr,
               (x1 - x0) * (y1 - y0), highest, most[0], off, most[1], runs ? "" : " NOT ALL AS RUNS", sums[0], sums[1]);
        passes++, bad += most[0] > 1 || most[1] > 1 || !runs;
    }
    printf("%d passes, %d with a value more than 1 of 255 off\n", passes, bad);
    return bad || !passes;
}
int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc > 1 && !strcmp(argv[1], "-")) return against_a_mac();
        srand(1), synthetic();
        return 0;
    }
}
