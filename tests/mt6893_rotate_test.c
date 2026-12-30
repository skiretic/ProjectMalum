// SPDX-License-Identifier: MIT
/* Host test of boards/experimental/retroid-pocket-4-pro/kext/rotate.c against a pixel by pixel copy. With an argument, times a full screen. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "rotate.h"

#define GUARD 0xdeadbeefu

static uint32_t *buffer(size_t words) {
    void *p = NULL;
    if (posix_memalign(&p, 64, words * 4)) abort();
    return p;
}

static int check(uint32_t w, uint32_t h, uint32_t extra, const uint32_t (*rects)[4], size_t count) {
    const uint32_t from_words = ((w + 1) & ~1u) + extra, to_words = ((h + 1) & ~1u) + extra;
    uint32_t *const from = buffer((size_t)from_words * h), *const to = buffer((size_t)to_words * (w + 2));
    uint32_t *const want = buffer((size_t)to_words * (w + 2));
    int bad = 0;
    for (size_t i = 0; i < (size_t)from_words * h; ++i) from[i] = (uint32_t)i * 2654435761u ^ 0x5a5a5a5au;
    for (size_t k = 0; k < count && !bad; ++k) {
        const uint32_t x = rects[k][0], y = rects[k][1], rw = rects[k][2], rh = rects[k][3];
        const struct rotation r = { from, to + to_words, from_words * 4, to_words * 4, w, h };   /* a guard row each side */
        for (size_t i = 0; i < (size_t)to_words * (w + 2); ++i) to[i] = want[i] = GUARD;
        for (uint64_t yy = y; yy < (uint64_t)y + rh && yy < h; ++yy)
            for (uint64_t xx = x; xx < (uint64_t)x + rw && xx < w; ++xx)
                want[(xx + 1) * to_words + (h - 1 - yy)] = from[yy * from_words + xx];
        rotate_rect(&r, x, y, rw, rh);
        if (memcmp(to, want, (size_t)to_words * (w + 2) * 4)) {
            printf("FAIL %ux%u extra %u: rectangle %u,%u %ux%u\n", w, h, extra, x, y, rw, rh);
            bad = 1;
        }
    }
    free(from), free(to), free(want);
    return bad;
}

int main(int argc, char **argv) {
    (void)argv;
    if (argc > 1) {
        enum { W = 1334, H = 750, FROM = 5376, TO = 3008, ROUNDS = 200 };
        uint32_t *const from = buffer(FROM / 4 * H), *const to = buffer(TO / 4 * W);
        memset(from, 1, FROM * H), memset(to, 0, TO * W);
        const struct rotation r = { from, to, FROM, TO, W, H };
        struct timespec a, b;
        clock_gettime(CLOCK_MONOTONIC, &a);
        for (int i = 0; i < ROUNDS; ++i) rotate_rect(&r, 0, 0, W, H);
        clock_gettime(CLOCK_MONOTONIC, &b);
        printf("%.3f ms\n", ((b.tv_sec - a.tv_sec) * 1e3 + (b.tv_nsec - a.tv_nsec) / 1e6) / ROUNDS);
        return 0;
    }
    int bad = 0;
    /* The device's size: all, the corners as single pixels and as console cells, the last partial text row. */
    static const uint32_t device[][4] = {
        { 0, 0, 1334, 750 }, { 0, 0, 1, 1 }, { 1333, 0, 1, 1 }, { 0, 749, 1, 1 }, { 1333, 749, 1, 1 },
        { 0, 0, 8, 16 }, { 1320, 0, 8, 16 }, { 0, 720, 8, 16 }, { 1320, 720, 8, 16 }, { 1328, 736, 8, 16 },
        { 8, 16, 24, 16 }, { 0, 736, 1334, 14 }, { 1, 1, 1332, 748 }, { 3, 5, 7, 11 }, { 667, 375, 101, 1 },
        { 667, 375, 1, 101 }, { 1334, 0, 1, 1 }, { 0, 750, 1, 1 }, { 5, 5, 0, 9 }, { 5, 5, 9, 0 },
        { 0, 0, 0xffffffffu, 0xffffffffu }, { 1330, 740, 0xffffffffu, 0xffffffffu }, { 0xffffffffu, 0xffffffffu, 4, 4 },
    };
    bad |= check(1334, 750, 0, device, sizeof device / sizeof *device);
    bad |= check(1334, 750, 10, device, sizeof device / sizeof *device);
    /* Small and odd sizes with every rectangle that starts in them, and some that reach past the edge. */
    static const uint32_t sizes[][2] = { { 1, 1 }, { 1, 7 }, { 7, 1 }, { 2, 2 }, { 5, 3 }, { 8, 8 }, { 9, 17 }, { 17, 9 } };
    for (size_t s = 0; s < sizeof sizes / sizeof *sizes; ++s) {
        const uint32_t w = sizes[s][0], h = sizes[s][1];
        uint32_t (*const all)[4] = malloc(sizeof *all * w * h * (w + 2) * (h + 2));
        size_t n = 0;
        for (uint32_t x = 0; x < w; ++x) for (uint32_t y = 0; y < h; ++y)
            for (uint32_t rw = 0; rw <= w + 1; ++rw) for (uint32_t rh = 0; rh <= h + 1; ++rh, ++n)
                all[n][0] = x, all[n][1] = y, all[n][2] = rw, all[n][3] = rh;
        for (uint32_t extra = 0; extra <= 6; extra += 2) bad |= check(w, h, extra, (const uint32_t (*)[4])all, n);
        free(all);
    }
    srand(6893);
    for (int i = 0; i < 300; ++i) {
        const uint32_t w = 1 + rand() % 90, h = 1 + rand() % 90;
        uint32_t rects[20][4];
        for (int k = 0; k < 20; ++k)
            rects[k][0] = rand() % (w + 2), rects[k][1] = rand() % (h + 2), rects[k][2] = rand() % (w + 4), rects[k][3] = rand() % (h + 4);
        bad |= check(w, h, 2 * (rand() % 4), (const uint32_t (*)[4])rects, 20);
    }
    puts(bad ? "rotate: FAIL" : "rotate: PASS");
    return bad;
}
