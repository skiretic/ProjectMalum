/* SPDX-License-Identifier: MIT */
/* How large the tiler's heap of a job is: the arithmetic, without the GPU (tests/g77/heap_test.c).
 *
 * The hardware puts every vertex that it shades into the heap, with its position and outputs, and lists of primitives for the
 * tiles. How much that is for a draw nobody documents. What has been measured on this GPU:
 *   - 512 K points, no indices: 150 MiB, about 300 bytes a vertex
 *   - the same with random 16-bit indices: 396 MiB, about 790 bytes an index. There were at most 65536 different vertices, so the number
 *     of different vertices is NO upper bound: a vertex is shaded again when the hardware has forgotten it
 *   - a grid of triangles with neighbours next to each other in the index buffer: right with 145 bytes an index (heap_place.m)
 * (the first two with Valkyrie, a Mesa for this chip, under Linux). A heap that is too small is not always reported: some of those
 * draws lost points in a job that ended well. So a smaller count needs a look at what was used, see 'learn'.
 *
 * Later, on macOS with this driver (heap_parts, marks in the heap, 16 bytes of outputs): 42 bytes a point without indices, 141 for each random
 * index, 144 with triangles. That is what the hardware is said to do (Arm GPU Best Practices, index-driven vertex shading): it shades
 * groups of four neighbouring numbers, so a random index costs four vertices with position and outputs, and about 13 bytes of lists.
 *
 * Counted bytes are half of what the heap must have. */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define MFV9_HEAP_CHUNK (2u << 20)
#define MFV9_HEAP_LEAST (2u << 20)
#define MFV9_HEAP_MOST (128u << 20) /* for a job with a large draw */
#define MFV9_HEAP_SHARED                                                                                     \
    (32u << 20) /* counted: so much of it is for several draws. The next one goes to another job */
#define MFV9_HEAP_BASE                                                                                       \
    (256u << 10) /* counted, when draws are counted low: lists of tiles, however little is drawn */
#define MFV9_HEAP_MARK (32u << 10) /* a marked line in each so many bytes shows what was used */
enum {
    MFV9_HEAP_ONE = 256,
    MFV9_HEAP_WATCHED = 32
}; /* factor 1; jobs to watch before draws are counted lower */

enum mfv9_heap_mode {
    MFV9_HEAP_PLAIN, /* also MALUM_HEAP=own: the same, but each pool keeps a large heap for itself (mfv9_job.c) */
    MFV9_HEAP_OLD, /* MALUM_HEAP=old: vertices without indices cost no more than others, and a heap never shrinks.
                    * =whole: the same, and a draw that is too large is refused, not cut */
    MFV9_HEAP_WATCH, /* =watch: heaps have marks, and stderr says what was used */
    MFV9_HEAP_LEARN, /* =learn: and draws are counted by that */
};

static inline uint64_t mfv9_heap_count(enum mfv9_heap_mode mode, bool indexed, uint32_t vertices,
                                       uint32_t instances, uint32_t varying_bytes) {
    /* 16 bytes for the position, 16 for the lists. Without indices no vertex is used twice, and 300 bytes were measured. */
    const uint32_t each = varying_bytes + (indexed || mode == MFV9_HEAP_OLD ? 32 : 160);
    const uint64_t n = (uint64_t)vertices * (instances ? instances : 1);
    return n > UINT64_MAX / 4096 / (each ? each : 1) ? UINT64_MAX / 4096 : n * each;
}
/* Indices in bad order. mfv9_heap_count() is enough as long as fewer than about every second index needs a new group of four vertices, which
 * holds for every mesh in a sensible order. Draws that count so much or more are looked at, if the CPU can read their indices; where it
 * can't, from MFV9_HEAP_TRY on they are tried out once (rp_draw). */
#define MFV9_HEAP_LOOK (512u << 10)
#define MFV9_HEAP_TRY (1u << 20)
/* How many of 256 indices need a group that is not among the last 16: of all indices, or of 16 samples from everywhere in a long list.
 * How many groups the hardware remembers nobody says; with fewer the answer is on the safe side. */
static inline uint32_t mfv9_heap_groups(const void *indices, uint32_t index_bytes, uint32_t n) {
    enum { KEPT = 16, WARM = 16, SAMPLE = 64, SAMPLES = 16 };
    const uint32_t samples = n > SAMPLE * SAMPLES ? SAMPLES : 1, each = samples > 1 ? SAMPLE : n;
    uint32_t seen = 0, fresh = 0;
    for (uint32_t s = 0; s < samples; s++) {
        const uint64_t at = samples > 1 ? (uint64_t)(n - each) * s / (samples - 1) : 0;
        uint32_t kept[KEPT], next = 0;
        memset(kept, 0xff, sizeof(kept));
        for (uint32_t i = 0; i < each; i++) {
            uint32_t x = 0;
            memcpy(&x, (const uint8_t *)indices + (at + i) * index_bytes, index_bytes); /* little endian */
            x >>= 2;
            bool have = false;
            for (uint32_t k = 0; k < KEPT; k++)
                have |= kept[k] == x;
            if (!have) kept[next++ % KEPT] = x;
            if (samples > 1 && i < WARM) continue;
            seen++, fresh += !have;
        }
    }
    return seen ? (fresh * 256 + seen - 1) / seen : 0;
}
/* The count for so many groups in 256 indices: four vertices for each, 16 bytes of lists an index, and an eighth more. */
static inline uint64_t mfv9_heap_count_groups(uint32_t groups, uint32_t vertices, uint32_t instances,
                                              uint32_t varying_bytes) {
    const uint64_t n = (uint64_t)vertices * (instances ? instances : 1);
    const uint64_t each = (uint64_t)groups * 4 * (16 + varying_bytes) + 16 * 256; /* in 1/256 bytes */
    return n > UINT64_MAX / 16 / each ? UINT64_MAX / 4096 : n * each / 256 * 9 / 16;
}
static inline uint64_t mfv9_heap_scaled(uint64_t count, uint32_t factor) {
    return (count * factor + MFV9_HEAP_ONE - 1) / MFV9_HEAP_ONE;
}

/* 2, 4, 8, 16, 32, 48, 64, 96, 128 MB */
static inline uint32_t mfv9_heap_larger(uint32_t bytes) {
    return bytes + (bytes < 32u << 20 ? bytes : bytes < 64u << 20 ? 16u << 20 : 32u << 20);
}
static inline uint32_t mfv9_heap_smaller(uint32_t bytes) {
    return bytes <= 32u << 20 ? bytes / 2 : bytes - (bytes <= 64u << 20 ? 16u << 20 : 32u << 20);
}
/* the smallest heap for that count; 0: there is none */
static inline uint32_t mfv9_heap_size(uint64_t count) {
    uint32_t bytes = MFV9_HEAP_LEAST;
    while (bytes / 2 < count && bytes < MFV9_HEAP_MOST)
        bytes = mfv9_heap_larger(bytes);
    return bytes / 2 < count ? 0 : bytes;
}

/* What jobs used, against their count at factor 1. */
struct mfv9_heap_learnt {
    uint32_t jobs,
        most;      /* watched ones that say something; the largest share used of twice the count, in 1/256 */
    uint32_t full; /* heaps that were used up, or nearly: pictures may lack something */
};
static inline void mfv9_heap_saw(struct mfv9_heap_learnt *l, uint64_t count, uint32_t used, uint32_t bytes) {
    if (!used) return;               /* it never ran, or marks do not work here: no reason to count less */
    if (bytes - used < bytes / 16) { /* how much it would have been nobody knows */
        l->full++;
        l->most = l->most < MFV9_HEAP_ONE / 2 ? MFV9_HEAP_ONE : l->most > 1024 ? 2048 : l->most * 2;
        return;
    }
    if (count < 1u << 20) return; /* mostly the lists that every job has */
    const uint64_t rest = used > 2 * MFV9_HEAP_BASE ? used - 2 * MFV9_HEAP_BASE : 0;
    const uint64_t share = (rest * MFV9_HEAP_ONE + 2 * count - 1) / (2 * count);
    if (share > l->most) l->most = share > 2048 ? 2048 : (uint32_t)share;
    l->jobs++;
}
/* Twice the largest share seen, so that half of a heap is still never counted on. */
static inline uint32_t mfv9_heap_factor(const struct mfv9_heap_learnt *l) {
    const uint32_t least = l->jobs < MFV9_HEAP_WATCHED ? MFV9_HEAP_ONE : MFV9_HEAP_ONE / 16;
    return 2 * l->most > least ? 2 * l->most : least;
}
