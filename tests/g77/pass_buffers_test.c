/* SPDX-License-Identifier: MIT */
/* The buffers of a pass (drivers/v3d71/air2v3d/runtime/mfcs/pass_buffers.inc): the table finds the same ones as looking at all of them, in
 * passes of every size, also when buffers share a handle or an address, and it looks at few on the way.
 *   pass_buffers           PASSED or FAILED
 *   pass_buffers search    without the table, as it was: has to end with FAILED */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "mfv3d.h"
#include "mfcs/pass_buffers.inc"

static int bad;
static uint32_t seed = 1;
static uint32_t chance(uint32_t n) { return (uint32_t)(((uint64_t)(seed = seed * 1664525u + 1013904223u) * n) >> 32); }
struct key { uint32_t handle, va; };
/* one pass: 'different' buffers, asked for 'asks' times, most of them again soon after the last time */
static void pass(const char *what, const struct key *keys, uint32_t different, uint32_t asks, bool search, double most) {
    struct rp_chunk *c = NULL;
    struct mf_bo **seen = calloc(different, sizeof(*seen));
    uint64_t looked = 0, by_all = 0;
    uint32_t wrong = 0, there = 0, newest = 0;
    for (uint32_t i = 0; i < asks; i++) {
        const uint32_t k = i < different ? i : chance(4) ? (newest + different - chance(different < 8 ? different : 8)) % different : chance(different);
        newest = k;
        struct mf_bo *b = rp_chunk_find(c, keys[k].handle, keys[k].va, search, &looked);
        wrong += b != seen[k] || b != rp_chunk_find(c, keys[k].handle, keys[k].va, true, &by_all);
        if (b) continue;
        if (!(b = rp_chunk_add(&c, keys[k].handle, keys[k].va))) exit(2);
        wrong += b->handle || b->offset; /* never one that is in use */
        b->handle = keys[k].handle, b->offset = keys[k].va, seen[k] = b, there++;
    }
    uint32_t listed = 0;
    for (const struct rp_chunk *n = c; n; n = n->next) listed += n->used;
    struct timespec a, z;
    uint64_t none = 0, more = 0;
    clock_gettime(CLOCK_MONOTONIC, &a);
    for (uint32_t i = 0; i < 200000; i++) none += rp_chunk_find(c, keys[i % different].handle, keys[i % different].va, search, &more) == NULL;
    clock_gettime(CLOCK_MONOTONIC, &z);
    const double each = (double)looked / asks, ns = ((z.tv_sec - a.tv_sec) * 1e9 + (z.tv_nsec - a.tv_nsec)) / 200000;
    const bool fine = !wrong && !none && there == different && listed == different && each <= most;
    bad += !fine;
    printf("%s, %4u buffers: looked at %6.2f for each question (all of them: %6.2f), %4.0f ns%s\n", what, different, each, (double)by_all / asks, ns, wrong ? ", WRONG" : fine ? "" : ", TOO MANY");
    for (struct rp_chunk *n; c; c = n) n = c->next, free(c);
    free(seen);
}
int main(int argc, char **argv) {
    const bool search = argc > 1 && !strcmp(argv[1], "search");
    static const uint32_t sizes[] = {1, 2, 20, 127, 128, 129, 219, 256, 257, 512, 1552};
    static struct key k[1552];
    for (unsigned s = 0; s < sizeof(sizes) / sizeof(sizes[0]); s++) {
        const uint32_t n = sizes[s], asks = n * 8 + 100;
        /* a table for each 128 buffers: one more look for each of them at the most, and what shares a list */
        const double most = 2 + n / 128 * 1.;
        for (uint32_t i = 0; i < n; i++) k[i] = (struct key){10 + i, 0x20000000u + i * 16384u};
        pass("own memory  ", k, n, asks, search, most);
        for (uint32_t i = 0; i < n; i++) k[i] = (struct key){7, 0x30000000u + i * 256u};
        pass("in one heap ", k, n, asks, search, most);
        for (uint32_t i = 0; i < n; i++) k[i] = (struct key){10 + i, 0};
        pass("no address  ", k, n, asks, search, most);
        for (uint32_t i = 0; i < n; i++) k[i] = (struct key){1 + i / 5, (chance(1 << 18) << 14) + i % 5 * 4096u};
        pass("at random   ", k, n, asks, search, most);
    }
    puts(bad ? "FAILED" : "PASSED");
    return bad != 0;
}
