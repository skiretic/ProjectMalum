/* SPDX-License-Identifier: MIT */
/* What the pictures of a program that take long wait for. Off unless MALUM_STALLS=MS is in its environment: then stderr gets a line for
 * each call into the renderer that took MS milliseconds or more, and one for each picture that did, with the time by kind.
 *   malum stall: at 12.345 s call 540 ms: allocate 530 (2, 97 MB) queue 3 (1)
 *   malum stall: at 12.360 s picture 561 ms: allocate 530 (2, 97 MB) queue 9 (14); this thread 548
 * "at" is the time since the start of the machine. In a call every millisecond counts for the innermost kind only. A picture ends where a pass
 * begins to draw into another IOSurface; its times are those of all threads, so together they can be more than the picture took. */
#pragma once
#include <stdint.h>
#include <stdbool.h>

enum mf_stall_kind {
    MF_STALL_COMPILE,  /* translate and compile shaders, or read them from disk */
    MF_STALL_ALLOCATE, /* the kernel makes a buffer */
    MF_STALL_FREE,     /* and takes one back */
    MF_STALL_RECLAIM, /* what is kept for reuse goes back, because there was no memory. Waits inside count as gpu */
    MF_STALL_OTHERS, /* no memory: until another thread's pass has ended */
    MF_STALL_TILES,  /* copies of textures in tiles */
    MF_STALL_QUEUE,  /* the kernel takes a job, and cleans the CPU's caches for it */
    MF_STALL_CLEAN,  /* cleaning asked for by itself */
    MF_STALL_GPU,    /* until a job has ended */
    MF_STALL_LOCK,   /* until another thread leaves the renderer */
    MF_STALL_KINDS
};
struct mf_stall {
    struct mf_stall *outer;
    uint64_t begin, inner, bytes; /* begin 0: the log is off */
    enum mf_stall_kind kind;
};
extern int mf_stall_ms; /* 0: off, below 0: the environment has not been read yet */
void mf_stall_begin(struct mf_stall *s, enum mf_stall_kind kind, uint64_t bytes);
void mf_stall_end(struct mf_stall *s);
/* a pass that draws into this IOSurface begins */
void mf_stall_picture(uint32_t surface);

static inline struct mf_stall *mf_stall_enter(struct mf_stall *s, enum mf_stall_kind kind, uint64_t bytes) {
    s->begin = 0;
    if (__builtin_expect(mf_stall_ms != 0, 0)) mf_stall_begin(s, kind, bytes);
    return s;
}
static inline void mf_stall_leave(struct mf_stall **s) {
    if (__builtin_expect((*s)->begin != 0, 0)) mf_stall_end(*s);
}
#define MF_STALL_CAT_(a, b) a##b
#define MF_STALL_CAT(a, b) MF_STALL_CAT_(a, b)
/* the rest of the block is of that kind */
#define MF_STALL(kind, bytes)                                                                                \
    struct mf_stall MF_STALL_CAT(mf_stall_, __LINE__);                                                       \
    struct mf_stall *const MF_STALL_CAT(mf_stall_at_, __LINE__)                                              \
        __attribute__((cleanup(mf_stall_leave), unused)) =                                                   \
            mf_stall_enter(&MF_STALL_CAT(mf_stall_, __LINE__), kind, bytes)
