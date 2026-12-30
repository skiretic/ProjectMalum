/* SPDX-License-Identifier: MIT */
/* heap_test: mfv9_heap.h, the arithmetic of the tiler's heap. Without a name all is tested, then again with each mistake put in, which must
 * be found. */
#include "mfv9_heap.h"
#include <stdio.h>
#include <stdlib.h>

static int mistake, bad;
enum { NONE, NO_INSTANCES, DIFFERENT_VERTICES, HALF, NEAR_FULL, NO_MARGIN, TOO_EARLY, LAST_NOT_MOST, NEVER_SMALLER, WRAPS, MISTAKES };
static const char *const names[] = {"none", "instances forgotten", "different vertices counted, not indices", "all of a heap counted on",
                                    "a full heap taken for a good one", "no margin over what was seen", "believed after one job",
                                    "the last job counts, not the worst", "a refused size is asked for again", "32-bit count"};
#define CHECK(x) do { if (!(x)) { bad++; if (!mistake) printf("heap_test.c:%d: %s\n", __LINE__, #x); } } while (0)

static uint64_t count(enum mfv9_heap_mode m, bool indexed, uint32_t v, uint32_t i, uint32_t bytes) {
    if (mistake == NO_INSTANCES) i = 1;
    if (mistake == DIFFERENT_VERTICES && indexed && v > 65536) v = 65536;
    const uint64_t n = mfv9_heap_count(m, indexed, v, i, bytes);
    return mistake == WRAPS ? (uint32_t)n : n;
}
static uint32_t size(uint64_t n) { return mfv9_heap_size(mistake == HALF ? n / 2 : n); }
static void saw(struct mfv9_heap_learnt *l, uint64_t n, uint32_t used, uint32_t bytes) {
    const uint32_t most = l->most;
    if (mistake == NEAR_FULL && used == bytes) return;
    mfv9_heap_saw(l, n, used, bytes);
    if (mistake == LAST_NOT_MOST && l->most == most) l->most = (uint32_t)(used * 256ull / (2 * n + 1));
    if (mistake == TOO_EARLY) l->jobs += MFV9_HEAP_WATCHED;
}
static uint32_t factor(const struct mfv9_heap_learnt *l) {
    return mistake == NO_MARGIN && l->jobs >= MFV9_HEAP_WATCHED ? l->most : mfv9_heap_factor(l);
}
/* how many draws of so much a job takes, as mfv9_job.c does it */
static uint32_t jobs(uint32_t draws, uint64_t each) {
    uint32_t n = 1; uint64_t used = 0;
    for (uint32_t i = 0; i < draws; i++) { if (used && used + each > MFV9_HEAP_SHARED) n++, used = 0; used += each; }
    return n;
}
static void all(void) {
    /* SuperTuxKart's draw that was refused: 606 indices, 504 instances, 112 bytes of outputs */
    const uint64_t kart = count(MFV9_HEAP_PLAIN, true, 606, 504, 112);
    CHECK(kart == 43981056);
    CHECK(size(kart) == 96u << 20);
    CHECK(count(MFV9_HEAP_OLD, true, 606, 504, 112) == kart);
    /* measured under Linux: 150 MiB for 512 K points; 396 MiB with indices, of which at most 64 K are different */
    CHECK(2 * count(MFV9_HEAP_PLAIN, false, 1 << 19, 1, 0) >= 150ull << 20);
    CHECK(2 * count(MFV9_HEAP_OLD, false, 1 << 19, 1, 0) < 150ull << 20); /* that is why it counts more now */
    CHECK(count(MFV9_HEAP_PLAIN, true, 1 << 19, 1, 0) == 32ull << 19);
    /* the largest numbers there are */
    CHECK(count(MFV9_HEAP_PLAIN, true, ~0u, ~0u, 508) > MFV9_HEAP_MOST);
    CHECK(count(MFV9_HEAP_PLAIN, true, 1 << 20, 1 << 12, 0) > MFV9_HEAP_MOST);
    CHECK(mfv9_heap_scaled(count(MFV9_HEAP_PLAIN, true, ~0u, ~0u, 508), 4096) > MFV9_HEAP_MOST);
    /* a heap is at least twice the count, the next smaller one is not, and all are whole chunks */
    for (uint64_t n = 1; n <= 64u << 20; n += 1 + n / 7) {
        const uint32_t b = size(n);
        CHECK(b >= 2 * n && b % MFV9_HEAP_CHUNK == 0 && b <= MFV9_HEAP_MOST);
        CHECK(b == MFV9_HEAP_LEAST || mfv9_heap_smaller(b) < 2 * n);
    }
    CHECK(!size((64u << 20) + 1));
    /* down from the largest: every size that there is, in turn, and an end */
    uint32_t steps = 0;
    for (uint32_t b = MFV9_HEAP_MOST; b > MFV9_HEAP_LEAST && steps < 99; steps++) {
        const uint32_t next = mistake == NEVER_SMALLER ? b : mfv9_heap_smaller(b);
        CHECK(next < b && mfv9_heap_larger(next) == b);
        b = next;
    }
    CHECK(steps == 8);

    /* learnt: nothing before 32 jobs, then twice the worst */
    struct mfv9_heap_learnt l = {0};
    const uint64_t n = 20u << 20;
    const uint32_t bytes = size(n);
    for (int i = 0; i < 31; i++) {
        saw(&l, n, (512u << 10) + (i == 7 ? 5u << 20 : 1u << 20), bytes);
        CHECK(factor(&l) == MFV9_HEAP_ONE);
    }
    saw(&l, n, 1u << 20, bytes);
    CHECK(factor(&l) == 64); /* 5 of 40 MB is 32/256, and twice that */
    CHECK(2 * mfv9_heap_scaled(n, factor(&l)) >= 2 * (5u << 20));
    CHECK(jobs(9 * 32, 1u << 20) == 9 && jobs(9 * 32, mfv9_heap_scaled(1u << 20, factor(&l))) == 3);
    /* small jobs say nothing: their lists would look like much */
    struct mfv9_heap_learnt s = {0};
    for (int i = 0; i < 99; i++) saw(&s, 1000, 300u << 10, MFV9_HEAP_LEAST);
    CHECK(!s.jobs && !s.most && factor(&s) == MFV9_HEAP_ONE);
    /* and jobs that used nothing did not run */
    for (int i = 0; i < 99; i++) saw(&s, n, 0, bytes);
    CHECK(!s.jobs && factor(&s) == MFV9_HEAP_ONE);
    /* a heap that was used up: more than ever before, at once, also before the 32nd job, and up to 16 times */
    saw(&l, n, bytes, bytes);
    CHECK(l.full == 1 && factor(&l) >= 2 * MFV9_HEAP_ONE);
    struct mfv9_heap_learnt f = {0};
    saw(&f, 1000, MFV9_HEAP_LEAST, MFV9_HEAP_LEAST);
    CHECK(f.full == 1 && factor(&f) == 2 * MFV9_HEAP_ONE);
    for (int i = 0; i < 9; i++) saw(&f, n, bytes, bytes);
    CHECK(factor(&f) == 16 * MFV9_HEAP_ONE);
    /* more than half of a heap of the old size: the margin is gone, so more from now on, not after 32 jobs */
    struct mfv9_heap_learnt m = {0};
    saw(&m, n, 30u << 20, bytes);
    CHECK(factor(&m) > MFV9_HEAP_ONE);
}
int main(int c, char **v) {
    if (c > 1) mistake = atoi(v[1]), all(), printf("%s: %d checks failed\n", names[mistake], bad), exit(bad != 0);
    all();
    int missed = 0;
    const int real = bad;
    for (mistake = 1; mistake < MISTAKES; mistake++) {
        bad = 0, all(), missed += !bad;
        if (!bad) printf("not found: %s\n", names[mistake]);
    }
    printf("heap: %s, %d of %d mistakes found\n", real || missed ? "FAILED" : "PASSED", MISTAKES - 1 - missed, MISTAKES - 1);
    return real || missed;
}
