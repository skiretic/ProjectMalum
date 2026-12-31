/* SPDX-License-Identifier: MIT */
/* Render jobs of the Mali v9 back end, for the job manager.
 *
 * A job is two chains: the draws (one malloc-vertex job each: vertices are shaded, binned and kept by the
 * hardware), and one fragment job. mf_submit_cl carries the addresses of their first jobs in bcl_start and
 * rcl_start; the kernel runs the first in the vertex slot and the second in the fragment slot.
 *   bcl       the draws' jobs, one after the other
 *   indirect  what they point at. Nothing in it refers to the job, so mf_job_append copies only the jobs
 *   rcl       tiler context, framebuffer, fragment job, the draw that loads tiles
 * Memory that is not drawn on is left alone: a tile is loaded and stored only if a primitive touches it.
 *
 * Beginning, joining, copying and ending a job, its list of buffers and its bookkeeping are after the V3D back end's
 * drivers/v3d71/metal/v3d/mfv3d_job.c, by Cosmo for Pectin and cam396 for Malum (both MIT). Which descriptors a job needs,
 * and what goes into them: after Mesa's src/panfrost (MIT). */
#include "mfv9_private.h"
#include "mfv9_heap.h"
#include "mfv3d_iokit.h"

#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

enum {
    VERTEX_BUFFER = 8,        /* entry of the buffer table behind the 8 of struct mf_draw */
    DRAWS_BYTES = 128 * 1024, /* 341 draws */
    INDIRECT_BYTES = 512 * 1024,
    RCL_BYTES = 8 * 1024,
    HEAP_CHUNK = MFV9_HEAP_CHUNK,
    HEAP_QUIET = 120, /* so many jobs in a row that need little, and a large heap goes */
};

/* ---- the tiler's heap ------------------------------------------------------------------------------
 * The hardware takes it in chunks that end at multiples of 2 MiB. If less than 64 KiB (measured, for a small picture) are left
 * before the first of them, vertices are wrong or missing, and the job ends well all the same (tests/g77/heap_place.m). The
 * kernel puts a buffer at any page, so the hardware gets only the whole chunks in it. */
static uint32_t heap_at(const struct mf_bo *bo) {
    return (bo->offset + HEAP_CHUNK - 1) & ~(uint32_t)(HEAP_CHUNK - 1);
}
static uint32_t heap_bytes(const struct mf_bo *bo) {
    const uint32_t before = heap_at(bo) - bo->offset;
    return bo->size > before ? (bo->size - before) & ~(uint32_t)(HEAP_CHUNK - 1) : 0;
}
static struct mf_bo *heap_create(struct mf_device *dev, uint32_t bytes, bool map) {
    /* One that isn't the smallest is asked for with a chunk more at once: making it, clearing it and giving it back only to learn where it lies
     * takes as long as the heap itself. */
    if (bytes > MFV9_HEAP_LEAST) return mf_bo_create_ex(dev, bytes + HEAP_CHUNK, "tiler heap", map);
    struct mf_bo *bo = mf_bo_create_ex(dev, bytes, "tiler heap", map);
    if (!bo || heap_bytes(bo) >= bytes) return bo;
    mf_bo_destroy(dev, bo);
    return mf_bo_create_ex(dev, bytes + HEAP_CHUNK, "tiler heap", map);
}

/* A heap that is watched has a marked line every 32 KiB. The next job of the pool looks which ones are gone. */
static pthread_mutex_t learnt_lock = PTHREAD_MUTEX_INITIALIZER;
static struct mfv9_heap_learnt learnt;
static _Atomic uint32_t heap_factor = MFV9_HEAP_ONE;

static enum mfv9_heap_mode heap_mode(void) {
    static _Atomic int known = -1;
    if (known < 0) {
        const char *s = getenv("MALUM_HEAP");
        known = !s                    ? MFV9_HEAP_PLAIN
                : !strcmp(s, "old")   ? MFV9_HEAP_OLD
                : !strcmp(s, "whole") ? MFV9_HEAP_OLD /* and rp_draw() cuts nothing */
                : !strcmp(s, "watch") ? MFV9_HEAP_WATCH
                : !strcmp(s, "learn") ? MFV9_HEAP_LEARN
                                      : MFV9_HEAP_PLAIN;
    }
    return (enum mfv9_heap_mode)known;
}
static bool heap_watched(void) {
    return heap_mode() >= MFV9_HEAP_WATCH && !mf_poison_heaps;
}
static void clean_line(const void *at) { /* and forget it: the next look sees what the GPU wrote */
    __asm__ volatile("dc civac, %0" ::"r"(at));
}
/* Marks the lines whose mark is gone, and returns how many bytes they stand for. 'low' and 'high': without a gap from the
 * beginning and from the end. */
static uint32_t heap_marks(struct mf_bo *bo, uint32_t *low, uint32_t *high) {
    uint8_t *heap = (uint8_t *)bo->map + (heap_at(bo) - bo->offset);
    const uint32_t n = heap_bytes(bo) / MFV9_HEAP_MARK;
    uint32_t gone = 0, last = 0;
    *low = n;
    for (uint32_t i = 0; i < n; i++)
        clean_line(heap + i * MFV9_HEAP_MARK);
    __asm__ volatile("dsb sy" ::: "memory");
    for (uint32_t i = 0; i < n; i++) {
        volatile uint32_t *w = (volatile uint32_t *)(heap + i * MFV9_HEAP_MARK);
        bool same = true;
        for (uint32_t k = 0; k < 16; k++)
            same = same && w[k] == (0x7fc3a500u ^ (i << 4 | k));
        if (same) {
            if (*low == n) *low = i;
            last = i + 1;
            continue;
        }
        gone++;
        for (uint32_t k = 0; k < 16; k++)
            w[k] = 0x7fc3a500u ^ (i << 4 | k);
        clean_line(heap + i * MFV9_HEAP_MARK);
    }
    __asm__ volatile("dsb sy" ::: "memory");
    *high = (n - last) * MFV9_HEAP_MARK;
    *low *= MFV9_HEAP_MARK;
    return gone * MFV9_HEAP_MARK;
}
static struct mf_bo *heap_new(struct mf_device *dev, uint32_t bytes) {
    if (!heap_watched()) return heap_create(dev, bytes, false);
    struct mf_bo *bo = heap_create(dev, bytes, true);
    if (bo && bo->map) {
        uint32_t low, high;
        bo->no_sync = true, bo->used = 64; /* cleaned here */
        heap_marks(bo, &low, &high);
    }
    return bo;
}
/* The pool's last job is done: what has it used? */
static void heap_look(struct mf_job_pool *pool) {
    struct mf_bo *bo = pool->tile_alloc;
    const uint64_t count = pool->heap_count;
    pool->heap_count = 0;
    if (!count || !bo || !bo->map || !heap_watched()) return;
    uint32_t low, high;
    const uint32_t bytes = heap_bytes(bo), used = heap_marks(bo, &low, &high);
    pthread_mutex_lock(&learnt_lock);
    static uint32_t jobs;
    const uint32_t n = ++jobs, full = learnt.full, most = learnt.most;
    mfv9_heap_saw(&learnt, count, used, bytes);
    if (heap_mode() == MFV9_HEAP_LEARN) heap_factor = mfv9_heap_factor(&learnt);
    const struct mfv9_heap_learnt l = learnt;
    const uint32_t factor = heap_factor;
    pthread_mutex_unlock(&learnt_lock);
    if (l.full != full)
        fprintf(stderr,
                "malum heap: FULL: %u of %u KiB used, %u draws, %llu KiB counted: a picture may lack parts\n",
                used >> 10, bytes >> 10, pool->heap_draws, (unsigned long long)(count >> 10));
    if (n > 200 && n % 64 && l.most == most) return; /* a game has hundreds of jobs a second */
    fprintf(stderr,
            "malum heap: job %u, %u draws, %llu KiB counted, %u of %u KiB used, %u from the beginning, %u "
            "from the end; "
            "most %u/256, factor %u/256, full %u\n",
            n, pool->heap_draws, (unsigned long long)(count >> 10), used >> 10, bytes >> 10, low >> 10,
            high >> 10, l.most, factor, l.full);
    if (n > 8 || !pool->rcl || !pool->rcl->map) return;
    /* what the hardware has left in the descriptors: the heap's, and the tiler context's address and state */
    const uint8_t *at = (const uint8_t *)pool->rcl->map + pool->heap_words;
    for (uint32_t i = 0; i < 5; i++)
        clean_line(at + 64 * i);
    __asm__ volatile("dsb sy" ::: "memory");
    const uint32_t *w = (const uint32_t *)at, *t = w + 16;
    fprintf(stderr, "malum heap: heap at %08x:", heap_at(bo));
    for (uint32_t i = 0; i < G77_HEAP_WORDS; i++)
        fprintf(stderr, " %08x", w[i]);
    fprintf(stderr, "; tiler:");
    for (uint32_t i = 0; i < G77_TILER_WORDS; i++)
        if (i < 8 || i >= 32) fprintf(stderr, " %08x", t[i]);
    fprintf(stderr, "\n");
}

/* A heap of more than HEAP_OWN belongs to nobody. A job that needs one borrows it from the shelf, and it goes back when the job has ended
 * (mf_job_pool_rest), for whichever job is the next. Before, each pool grew its own, through every size up to the one it needed: for one
 * full pass the kernel made and cleared over 300 MB, once for every pool, and again after some quiet pictures. MALUM_HEAP=own: as before. */
enum {
    HEAP_OWN = 8 << 20, /* the next size is 16 MB. A small one can have a chunk more than was asked for */
    HEAP_SHELF = 8,
};
#define HEAP_TOTAL (256u << 20) /* of large heaps: beyond that a job waits for one instead */
#define HEAP_REFUSED_NS 30000000000ull
#define HEAP_IDLE_NS 20000000000ull /* so long without a use, and one goes back to the kernel */
static pthread_mutex_t shelf_lock = PTHREAD_MUTEX_INITIALIZER;
static struct {
    struct mf_bo *bo;
    uint64_t since;
} shelf[HEAP_SHELF];
static _Atomic uint32_t shelf_count;
static _Atomic uint64_t large_total; /* bytes, on the shelf or not */
/* Where the kernel refused one, those there are have to do for a while. Asking each time costs all that is kept for reuse. */
static _Atomic uint64_t large_limit = HEAP_TOTAL, large_limit_until;
static uint64_t heap_limit(void) {
    if (large_limit != HEAP_TOTAL && mf_perf_now_ns() > large_limit_until) large_limit = HEAP_TOTAL;
    return large_limit;
}
static bool heap_lent(void) {
    static _Atomic int known = -1;
    if (known < 0) {
        const char *s = getenv("MALUM_HEAP");
        known = !s || (strcmp(s, "own") && strcmp(s, "old") && strcmp(s, "whole"));
    }
    return known && !mf_poison_heaps;
}
static bool heap_is_large(const struct mf_bo *bo) {
    return bo && heap_bytes(bo) > HEAP_OWN + HEAP_CHUNK;
}
static void heap_drop(struct mf_device *dev, struct mf_bo *bo) {
    if (heap_lent() && heap_is_large(bo)) large_total -= bo->size;
    mf_bo_destroy(dev, bo);
}
/* The smallest one that has 'bytes'. */
static struct mf_bo *shelf_take(uint32_t bytes) {
    if (!shelf_count) return NULL;
    struct mf_bo *bo = NULL;
    pthread_mutex_lock(&shelf_lock);
    unsigned best = HEAP_SHELF;
    for (unsigned i = 0; i < HEAP_SHELF; i++)
        if (shelf[i].bo && heap_bytes(shelf[i].bo) >= bytes &&
            (best == HEAP_SHELF || heap_bytes(shelf[i].bo) < heap_bytes(shelf[best].bo)))
            best = i;
    if (best < HEAP_SHELF) bo = shelf[best].bo, shelf[best].bo = NULL, shelf_count--;
    pthread_mutex_unlock(&shelf_lock);
    return bo;
}
static void shelf_put(struct mf_device *dev, struct mf_bo *bo) {
    pthread_mutex_lock(&shelf_lock);
    unsigned at = 0;
    for (unsigned i = 0; i < HEAP_SHELF && shelf[at].bo; i++)
        if (!shelf[i].bo || shelf[i].since < shelf[at].since) at = i;
    struct mf_bo *old = shelf[at].bo;
    shelf[at].bo = bo, shelf[at].since = mf_perf_now_ns();
    shelf_count += !old;
    pthread_mutex_unlock(&shelf_lock);
    if (old) heap_drop(dev, old);
}
/* Those without a use for HEAP_IDLE_NS, or all. */
static uint64_t shelf_clear(struct mf_device *dev, bool all) {
    if (!shelf_count) return 0;
    const uint64_t now = mf_perf_now_ns();
    uint64_t freed = 0;
    for (unsigned i = 0; i < HEAP_SHELF; i++) {
        pthread_mutex_lock(&shelf_lock);
        struct mf_bo *bo = shelf[i].bo;
        if (bo && (all || now - shelf[i].since > HEAP_IDLE_NS))
            shelf[i].bo = NULL, shelf_count--;
        else
            bo = NULL;
        pthread_mutex_unlock(&shelf_lock);
        if (!bo) continue;
        freed += bo->size;
        heap_drop(dev, bo);
    }
    return freed;
}
uint64_t mf_heaps_give_back(struct mf_device *dev) {
    return shelf_clear(dev, true);
}
/* For a job of a pool. 'more' false: only one that is there already. */
static struct mf_bo *heap_borrow(struct mf_device *dev, uint32_t bytes, bool more) {
    struct mf_bo *bo = shelf_take(bytes);
    if (bo || !more) return bo;
    /* few sizes, so that they fit each other */
    const uint32_t size = bytes <= 32u << 20 ? 32u << 20 : bytes <= 64u << 20 ? 64u << 20 : bytes;
    if (large_total + size > heap_limit()) shelf_clear(dev, true); /* those there are too small */
    bo = heap_new(dev, size);
    if (!bo && size > bytes) bo = heap_new(dev, bytes);
    if (bo)
        large_total += bo->size;
    else if (large_total) {
        large_limit_until = mf_perf_now_ns() + HEAP_REFUSED_NS;
        large_limit = large_total;
    }
    return bo;
}
/* The pool's last job has ended. */
void mf_job_pool_rest(struct mf_device *dev, struct mf_job_pool *pool) {
    if (!heap_lent() || !heap_is_large(pool->tile_alloc)) return;
    heap_look(pool);
    shelf_put(dev, pool->tile_alloc);
    pool->tile_alloc = pool->heap_own, pool->heap_own = NULL;
}

/* A heap that one large draw needed does not stay for good. */
static void heap_shrink(struct mf_device *dev, struct mf_job_pool *pool) {
    if (!pool->tile_alloc || heap_mode() == MFV9_HEAP_OLD) return;
    const uint32_t want = mfv9_heap_size(pool->heap_need);
    if (!want || want > heap_bytes(pool->tile_alloc) / 4) {
        pool->heap_quiet = pool->heap_need = 0;
        return;
    }
    if (++pool->heap_quiet < HEAP_QUIET) return;
    struct mf_bo *bo = heap_new(dev, want);
    if (bo) mf_bo_destroy(dev, pool->tile_alloc), pool->tile_alloc = bo;
    pool->heap_quiet = pool->heap_need = 0;
}

/* ---- memory --------------------------------------------------------------------------------------- */
static uint32_t offset(const struct mf_cl *cl) {
    return (uint32_t)(cl->next - cl->base);
}

static uint32_t *take(struct mf_cl *cl, uint32_t bytes, uint32_t align, uint32_t *va) {
    static uint32_t scratch[512]; /* the job has failed: nobody reads it */
    const uint32_t at = (offset(cl) + align - 1) & ~(align - 1);
    if (at + bytes > cl->size) {
        cl->job->failed = true;
        *va = 0;
        return scratch;
    }
    uint32_t *p = (uint32_t *)(cl->base + at);
    memset(p, 0, bytes);
    cl->next = cl->base + at + bytes;
    *va = cl->bo->offset + at;
    return p;
}

/* The place of a buffer in the job's list; two records with one handle are one buffer. '*slot': where in the table it is, or
 * would be. The table has twice as many places as the list, so there is always a free one. */
static int find_bo(const struct mf_job *job, const struct mf_bo *bo, uint32_t *slot) {
    const uint32_t mask = sizeof(job->bo_places) / sizeof(job->bo_places[0]) - 1;
    uint32_t h = (bo->handle ? bo->handle : (uint32_t)((uintptr_t)bo >> 4)) * 0x9e3779b1u >> 16;
    for (;; h++) {
        const uint32_t at = job->bo_places[h & mask];
        *slot = h & mask;
        if (!at) return -1;
        const struct mf_bo *have = job->bos[at - 1];
        if (have == bo || (bo->handle && have->handle == bo->handle)) return (int)at - 1;
    }
}
int mfv9_job_find(const struct mf_job *job, const struct mf_bo *bo) {
    uint32_t slot;
    return find_bo(job, bo, &slot);
}
static void append_bo(struct mf_job *job, struct mf_bo *bo) {
    uint32_t slot;
    if (find_bo(job, bo, &slot) < 0) job->bo_places[slot] = (uint16_t)(job->bo_count + 1);
    job->bos[job->bo_count++] = bo;
}

void mf_job_add_bo(struct mf_job *job, struct mf_bo *bo) {
    const int have = mfv9_job_find(job, bo);
    if (have >= 0) {
        if (!bo->no_sync) job->bos[have]->no_sync = false;
        return;
    }
    if (job->bo_count >= mf_job_bos(job->dev)) {
        job->failed = true;
        return;
    }
    append_bo(job, bo);
}

static void cl_init(struct mf_cl *cl, struct mf_job *job, struct mf_bo *bo) {
    *cl = (struct mf_cl){.job = job, .bo = bo, .base = bo->map, .next = bo->map, .size = bo->size};
    mf_job_add_bo(job, bo);
}

/* ---- surfaces -------------------------------------------------------------------------------------- */
void mf_surface_init_raster(struct mf_surface *s, struct mf_bo *bo, uint32_t offset_, uint32_t width,
                            uint32_t height, uint32_t stride, enum mf_format fmt) {
    *s = (struct mf_surface){.bo = bo,
                             .offset = offset_,
                             .width = width,
                             .height = height,
                             .stride = stride,
                             .tiling = MF_TILING_RASTER,
                             .format = fmt};
}
/* There is no tiling unit to copy into another layout, and textures can be sampled as they are: size 0
 * makes the compositor keep to them. */
uint32_t mf_surface_uif_size_fmt(uint32_t w, uint32_t h, enum mf_format fmt) {
    /* but depth and stencil between two jobs of a pass, in rows */
    return fmt == MF_FORMAT_D32F ? ((w * 4 + 127) & ~127u) * h
           : fmt == MF_FORMAT_S8 ? ((w + 127) & ~127u) * h
                                 : 0;
}
void mf_surface_init_uif(struct mf_surface *s, struct mf_bo *bo, uint32_t offset_, uint32_t w, uint32_t h,
                         enum mf_format fmt) {
    /* 128: with 4 samples, half a row is one of a sample, and that is a multiple of 64 */
    mf_surface_init_raster(s, bo, offset_, w, h, (w * mf_format_cpp(fmt) + 127) & ~127u, fmt);
}
bool mf_tfu_raster_to_uif(struct mf_device *dev, const struct mf_surface *src, const struct mf_surface *dst,
                          struct mf_submit_tfu *out) {
    (void)dev, (void)src, (void)dst, (void)out;
    return false;
}

/* ---- begin ----------------------------------------------------------------------------------------- */
static bool target_fits(const struct mf_surface *s) {
    /* the hardware writes linear targets in units of 64 bytes */
    return s->bo && s->tiling == MF_TILING_RASTER && mfv9_format(s->format).ok &&
           !mfv9_format(s->format).no_target && s->width && s->height && s->width <= 65535 &&
           s->height <= 65535 && !((s->bo->offset + s->offset) & 63) && !(s->stride & 63);
}

/* mf_poison_heaps: the pool's last job is done. The ends of the heap are enough: the hardware starts there. */
static void poison_heap(struct mf_device *dev, struct mf_job_pool *pool) {
    enum { FIRST = 512 * 1024, LAST = 64 * 1024 };
    struct mf_bo *bo = pool->tile_alloc;
    if (bo && !bo->map) {
        struct mf_bo *mapped = heap_create(dev, heap_bytes(bo), true);
        if (!mapped || !mapped->map) return mf_bo_destroy(dev, mapped);
        mf_bo_destroy(dev, bo);
        pool->tile_alloc = bo = mapped;
        bo->no_sync = true, bo->used = 64; /* cleaned here */
        mf_poison(bo->map,
                  bo->size); /* all of it: the zeros of the allocation are still in the CPU's cache */
    }
    if (!bo) return;
    uint8_t *heap = (uint8_t *)bo->map + (heap_at(bo) - bo->offset);
    mf_poison(heap, FIRST);
    mf_poison(heap + heap_bytes(bo) - LAST, LAST);
}

static bool begin(struct mf_job *job, struct mf_job_pool *pool) {
    struct mf_device *dev = job->dev;
    job->layers = 1;
    job->has_color = true;
    job->width = job->color.width;
    job->height = job->color.height;
    job->tile_w = job->tile_h = 16;
    job->draw_tiles_x = (job->width + 15) / 16;
    job->draw_tiles_y = (job->height + 15) / 16;
    struct mf_job_pool own = {0};
    if (!pool) pool = &own;
    job->pooled = pool != &own;
    job->pool = job->pooled ? pool : NULL;
    if (!pool->bcl) pool->bcl = mf_bo_create(dev, pool->bcl_size ? pool->bcl_size : DRAWS_BYTES, "draws");
    if (!pool->indirect)
        pool->indirect =
            mf_bo_create(dev, pool->indirect_size ? pool->indirect_size : INDIRECT_BYTES, "indirect");
    if (!pool->rcl) pool->rcl = mf_bo_create(dev, RCL_BYTES, "fragment");
    heap_look(pool);
    if (heap_lent())
        mf_job_pool_rest(dev, pool), shelf_clear(dev, false);
    else
        heap_shrink(dev, pool);
    if (!pool->tile_alloc) pool->tile_alloc = heap_new(dev, MFV9_HEAP_LEAST);
    job->bcl_bo = pool->bcl;
    job->indirect_bo = pool->indirect;
    job->rcl_bo = pool->rcl;
    if (mf_poison_heaps && job->pooled) poison_heap(dev, pool);
    job->tile_alloc = pool->tile_alloc;
    if (!job->bcl_bo || !job->rcl_bo || !job->indirect_bo || !job->tile_alloc) return false;
    cl_init(&job->bcl, job, job->bcl_bo);
    cl_init(&job->rcl, job, job->rcl_bo);
    cl_init(&job->indirect, job, job->indirect_bo);
    if (heap_factor < MFV9_HEAP_ONE) job->heap_used = MFV9_HEAP_BASE;
    mf_job_add_bo(job, job->tile_alloc);
    for (uint32_t i = 0; i < mfv9_targets(job); i++)
        if (mfv9_target(job, i)->bo) mf_job_add_bo(job, mfv9_target(job, i)->bo);
    return true;
}
/* All but the list of buffers: it is read only up to bo_count. WindowServer begins thousands of jobs a second. */
static void job_clear(struct mf_job *job) {
    memset(job, 0, offsetof(struct mf_job, bos));
    memset(&job->bo_count, 0, sizeof(*job) - offsetof(struct mf_job, bo_count));
}
bool mf_job_begin_pooled_mrt(struct mf_device *dev, struct mf_job *job, struct mf_job_pool *pool,
                             const struct mf_surface *color0, const struct mf_surface *color1,
                             enum mf_load_action load, const float clear_color[4]) {
    job_clear(job);
    job->dev = dev;
    if (!color0 || !target_fits(color0) || (color1 && !target_fits(color1))) return false;
    job->color = *color0;
    if (color1) job->color1 = *color1, job->has_color1 = true;
    job->load = load;
    if (clear_color) memcpy(job->clear_color, clear_color, sizeof(job->clear_color));
    return begin(job, pool);
}

bool mf_job_begin_targets_layers(struct mf_device *dev, struct mf_job *job, struct mf_job_pool *pool,
                                 const struct mf_rt_target *rts, uint32_t nrt, uint32_t width,
                                 uint32_t height, uint32_t samples, uint32_t layers) {
    job_clear(job);
    job->dev = dev;
    if ((samples != 1 && samples != 4) || layers > 1 || nrt > MF_MAX_RTS || !width || !height) return false;
    for (uint32_t i = 0; i < nrt; i++) {
        const struct mf_surface *to = &rts[i].resolve;
        if (!rts[i]
                 .surf
                 .bo) { /* a pass may leave attachments out: only in the tile buffer, never loaded or written */
            job->rt[i] =
                (struct mf_rt_target){.surf.format = MF_FORMAT_RGBA8_UNORM, .load = MF_LOAD_DONT_CARE};
            continue;
        }
        /* the pass is as large as its smallest attachment */
        if (!target_fits(&rts[i].surf) || rts[i].surf.width < width || rts[i].surf.height < height ||
            (samples == 4 ? rts[i].surf.stride & 127 : to->bo != NULL) ||
            (to->bo && (!target_fits(to) || to->width < width || to->height < height)))
            return false;
        job->rt[i] = rts[i];
    }
    job->general = true;
    job->msaa = samples == 4;
    job->nrt = nrt;
    if (nrt) job->color = job->rt[0].surf;
    job->color.width = width, job->color.height = height; /* also with depth and stencil alone */
    return begin(job, pool);
}

bool mf_job_begin_pooled(struct mf_device *dev, struct mf_job *job, struct mf_job_pool *pool,
                         const struct mf_surface *color, enum mf_load_action load,
                         const float clear_color[4]) {
    return mf_job_begin_pooled_mrt(dev, job, pool, color, NULL, load, clear_color);
}
bool mf_job_begin(struct mf_device *dev, struct mf_job *job, const struct mf_surface *color,
                  enum mf_load_action load, const float clear_color[4]) {
    return mf_job_begin_pooled_mrt(dev, job, NULL, color, NULL, load, clear_color);
}

void mf_job_pool_finish(struct mf_device *dev, struct mf_job_pool *pool) {
    mf_bo_destroy(dev, pool->bcl);
    mf_bo_destroy(dev, pool->rcl);
    mf_bo_destroy(dev, pool->indirect);
    heap_drop(dev, pool->tile_alloc);
    mf_bo_destroy(dev, pool->heap_own);
    memset(pool, 0, sizeof(*pool));
}
void mf_job_destroy(struct mf_job *job) {
    if (!job->pooled) {
        struct mf_job_pool own = {.bcl = job->bcl_bo, .rcl = job->rcl_bo, .indirect = job->indirect_bo};
        mf_bo_destroy(job->dev, job->tile_alloc); /* never a borrowed one */
        mf_job_pool_finish(job->dev, &own);
    }
    job->bcl_bo = job->rcl_bo = job->indirect_bo = job->tile_alloc = NULL;
}

uint64_t mf_draw_heap(const struct mf_draw *d) {
    if (d->heap_count) return d->heap_count;
    return mfv9_heap_scaled(mfv9_heap_count(heap_mode(), d->index_bo != NULL, d->vertex_count,
                                            d->instance_count, mfv9_program(&d->pipeline->vs)->varying_bytes),
                            heap_factor);
}
/* What it counts by the order of its indices, or, if they can't be read (NULL), in the worst order. 0: no reason to ask. */
uint64_t mf_draw_heap_order(const struct mf_draw *d, const void *indices) {
    const enum mfv9_heap_mode mode = heap_mode();
    if (!d->index_bo || mode == MFV9_HEAP_OLD || mode == MFV9_HEAP_LEARN ||
        mf_draw_heap(d) < (indices ? MFV9_HEAP_LOOK : MFV9_HEAP_TRY))
        return 0;
    const uint32_t groups =
        indices ? mfv9_heap_groups(indices, d->index_type == MF_INDEX_U32 ? 4 : 2, d->vertex_count) : 256;
    return mfv9_heap_count_groups(groups, d->vertex_count, d->instance_count,
                                  mfv9_program(&d->pipeline->vs)->varying_bytes);
}
void mf_job_heap_exact(struct mf_job *job) {
    const uint64_t bytes = 2 * job->heap_used & ~(uint64_t)(HEAP_CHUNK - 1);
    job->heap_limit = bytes > HEAP_CHUNK ? (uint32_t)bytes : HEAP_CHUNK;
}
static uint32_t heap_given(const struct mf_job *job) {
    const uint32_t bytes = heap_bytes(job->tile_alloc);
    return job->heap_limit && job->heap_limit < bytes ? job->heap_limit : bytes;
}
bool mfv9_heap_full(const struct mf_job *job, const struct mf_draw *d) {
    return job->draw_count && job->heap_used + mf_draw_heap(d) > MFV9_HEAP_SHARED;
}
bool mf_job_has_room(const struct mf_job *job, uint32_t bcl_bytes, uint32_t indirect_bytes) {
    return !job->failed && (!job->draw_count || job->heap_used < heap_bytes(job->tile_alloc) / 2) &&
           offset(&job->bcl) + bcl_bytes < job->bcl.size &&
           offset(&job->indirect) + indirect_bytes < job->indirect.size;
}

/* ---- what a job touches ----------------------------------------------------------------------------- */
static bool rect_clip(const struct mf_job *job, const struct mf_rect *in, struct mf_rect *r) {
    r->x0 = in->x0 > 0 ? in->x0 : 0;
    r->y0 = in->y0 > 0 ? in->y0 : 0;
    r->x1 = in->x1 < (int)job->width ? in->x1 : (int)job->width;
    r->y1 = in->y1 < (int)job->height ? in->y1 : (int)job->height;
    return r->x0 < r->x1 && r->y0 < r->y1;
}
static void rect_add(struct mf_rect *to, const struct mf_rect *r) {
    if (to->x1 <= to->x0 || to->y1 <= to->y0) {
        *to = *r;
        return;
    }
    if (r->x0 < to->x0) to->x0 = r->x0;
    if (r->y0 < to->y0) to->y0 = r->y0;
    if (r->x1 > to->x1) to->x1 = r->x1;
    if (r->y1 > to->y1) to->y1 = r->y1;
}

/* Tiles without primitives cost nothing already, so only the extent matters. It is kept in store_bounds. */
void mf_job_cover(struct mf_job *job, const struct mf_rect *touch, uint32_t ntouch,
                  const struct mf_rect *full, uint32_t nfull) {
    (void)full, (void)nfull;
    if (!job->tile_cover) return;
    job->cover_draws++;
    struct mf_rect r;
    for (uint32_t i = 0; i < ntouch; i++)
        if (rect_clip(job, &touch[i], &r)) rect_add(&job->store_bounds, &r);
}

/* the pixels the fragment job goes over; empty: none */
static bool zs_cleared(const struct mf_job *job);
static struct mf_rect extent(const struct mf_job *job) {
    const struct mf_rect all = {0, 0, (int)job->width, (int)job->height};
    if ((!job->general && job->load != MF_LOAD_LOAD) || !job->render_bbox_only || zs_cleared(job)) return all;
    const struct mf_rect draws = {(int)job->bb_x0, (int)job->bb_y0, (int)job->bb_x1, (int)job->bb_y1};
    return job->tile_cover && job->draw_count && job->cover_draws == job->draw_count ? job->store_bounds
                                                                                     : draws;
}
uint64_t mf_job_render_px(const struct mf_job *job) {
    const struct mf_rect r = extent(job);
    return r.x1 > r.x0 && r.y1 > r.y0 ? (uint64_t)(r.x1 - r.x0) * (uint64_t)(r.y1 - r.y0) : 0;
}

/* ---- a draw ----------------------------------------------------------------------------------------- */
struct draw_state {
    struct mf_job *job;
    const struct mf_draw *draw;
    uint64_t resources, storage;
};

static uint32_t clip(float v, uint32_t limit) {
    return v <= 0 ? 0 : v >= (float)limit ? limit : (uint32_t)v;
}

static bool environment(struct draw_state *s, struct g77_shader_env *e, const struct mf_shader *sh,
                        bool varying) {
    const struct mfv9_program *g = mfv9_program(sh);
    const struct a2m_program *p = &g->p;
    uint32_t fau = 0;
    if (p->fau_words) {
        uint32_t *w = take(&s->job->indirect, (p->fau_words * 4 + 7) & ~7u, 64, &fau);
        if (s->job->failed) return false;
        memcpy(w, p->fau, p->fau_words * 4);
        for (uint32_t i = 0; i < p->fau_words; i++) {
            if (!(p->fau_from_buffer[i / 32] >> i % 32 & 1)) continue;
            const uint32_t buffer = p->fau[i] >> 16, at = p->fau[i] & 0xffff;
            const struct mf_draw *d = s->draw;
            const bool list = d->ubos != NULL;
            const struct mf_bo *bo = buffer >= (list ? d->ubo_count : 8) ? NULL
                                     : list                              ? d->ubos[buffer]
                                                                         : d->ubo_bo[buffer];
            const uint32_t place = bo ? (list ? d->ubo_offsets[buffer] : d->ubo_offset[buffer]) + at : 0;
            if (!bo || !bo->map) return false; /* compiled for a buffer the CPU writes */
            w[i] = 0;
            if (place + 4 <= bo->size) memcpy(&w[i], (const uint8_t *)bo->map + place, 4);
        }
        if (p->stage == 0 /* vertex */ && p->sysval_words) {
            const struct mf_draw *d = s->draw;
            const float z0 = d->vp_zmin, z1 = d->vp_zmin == 0 && d->vp_zmax == 0 ? 1.0f : d->vp_zmax;
            const float view[6] = {d->vp_w / 2,           -d->vp_h / 2,          z1 - z0,
                                   d->vp_x + d->vp_w / 2, d->vp_y + d->vp_h / 2, z0};
            const uint32_t n = p->sysval_words < 6 ? p->sysval_words : 6;
            memcpy(w, view, n * 4);
            if (p->sysval_words > A2M_SYS_FIRST_VERTEX)
                w[A2M_SYS_FIRST_VERTEX] = d->index_bo ? (uint32_t)d->base_vertex : d->first_vertex;
            if (p->sysval_words > A2M_SYS_BASE_INSTANCE) w[A2M_SYS_BASE_INSTANCE] = d->first_instance;
        } else if (p->sysval_words) {
            if (p->sysval_words > A2M_SYS_BLEND_CONSTANT) {
                static const float black[4];
                memcpy(w + A2M_SYS_BLEND_CONSTANT, s->draw->has_blend_color ? s->draw->blend_color : black,
                       4 * (p->sysval_words - A2M_SYS_BLEND_CONSTANT));
            }
            for (uint32_t i = 0; i < p->sysval_words && i < 8; i++)
                w[A2M_SYS_RT_CONVERSION + i] =
                    i < mfv9_targets(s->job) ? mfv9_format(mfv9_target(s->job, i)->format).tile_format : 0;
        }
    }
    *e = (struct g77_shader_env){.resources = s->resources,
                                 .shader = varying ? g->varying_program_va : g->program_va,
                                 .thread_storage = s->storage,
                                 .fau = fau,
                                 .fau_count = (p->fau_words + 1) / 2};
    return true;
}

/* The size of a client's memory is that of the texture in it, wherever that begins, and other things can be bound there. Where the client's
 * buffer ends is known all the same, and it has to be said: the hardware shades vertices in groups of four neighbouring numbers, also those
 * that no index names. Behind the last vertex of a full buffer it reads up to three more. Behind the size given here it gets zeros; behind
 * the memory, with a larger size, a fault, and the job is lost. */
static uint32_t bytes_behind(const struct mf_bo *bo, uint32_t at) {
    if (bo->end && bo->end != ~0u) return bo->end > at ? bo->end - at : 0;
    return bo->size == ~0u || bo->client_mapped ? 1u << 30 : bo->size > at ? bo->size - at : 0;
}

static uint32_t levels_of(const struct mf_surface *x) {
    return x && x->levels > 1 && (x->level_at || x->planes) ? x->levels : 1;
}
static uint32_t planes_of(const struct mf_surface *x) {
    return levels_of(x) * (x && x->cube ? 6 : x && x->layers > 1 ? x->layers : 1);
}
/* The planes of a texture that an earlier draw of this job had, too: arrays have up to 128, 4 KB, and games draw hundreds of times with
 * the same ones. 0: none, and 'at' is where they will be. */
static uint32_t known_planes(struct mf_job *job, const struct mf_surface *x, uint32_t at) {
    const uint32_t level1 = levels_of(x) > 1 && !x->planes ? x->level_at[1] : 0;
    const uint32_t kept = sizeof(job->planes) / sizeof(job->planes[0]);
    for (uint32_t i = 0; i < kept; i++) {
        const struct mf_surface *y = &job->planes[i].of;
        if (job->planes[i].va && y->bo == x->bo && y->offset == x->offset && y->width == x->width &&
            y->height == x->height && y->stride == x->stride && y->format == x->format &&
            levels_of(y) == levels_of(x) && y->layers == x->layers && y->cube == x->cube &&
            y->planes == x->planes && job->planes[i].level1 == level1)
            return job->planes[i].va;
    }
    const uint32_t n = job->planes_next++ % kept;
    job->planes[n].of = *x, job->planes[n].level1 = level1, job->planes[n].va = at;
    return 0;
}
static void texture(struct mf_job *job, const struct mf_texture_binding *b, uint32_t *tx, uint32_t *pl,
                    uint32_t pl_va, uint32_t *sm) {
    const struct mf_surface *x = b->surface;
    const struct mfv9_format f = mfv9_format(x->format);
    const uint32_t levels = levels_of(x);
    if (!f.ok || (x->tiling != MF_TILING_RASTER && (!x->planes || levels > x->plane_levels)))
        job->failed = true;
    for (uint32_t i = 0; pl && i < planes_of(x) && !job->failed; i++, pl += 8) {
        if (x->planes) {
            memcpy(pl, x->planes + 8 * (i / levels * x->plane_levels + i % levels), 32);
            continue;
        }
        const uint32_t l = i % levels, stride = l ? x->level_stride[l] : x->stride,
                       height = x->height >> l ? x->height >> l : 1,
                       rows = f.ok ? (height + f.side - 1) / f.side : height,
                       at = x->bo->offset + (l ? x->level_at[l] : x->offset) + i / levels * stride * rows;
        if (f.astc8)
            g77_plane_astc8(pl, at, stride, rows, !f.srgb);
        else
            g77_plane_linear(pl, at, stride, rows, f.clump);
    }
    g77_texture_2d(tx, x->width, x->height, f.texture, pl_va);
    if (f.side > 1 || x->tiling != MF_TILING_RASTER) g77_texture_interleaved(tx);
    if (levels > 1) g77_texture_levels(tx, levels);
    if (x->cube) g77_texture_cube(tx);
    if (x->layers > 1) g77_texture_layers(tx, x->layers);
    if (b->swizzle_explicit) { /* MTLTextureSwizzle: zero, one, red .. alpha */
        static const uint8_t channel[] = {4, 5, 0, 1, 2, 3};
        uint32_t s = 0;
        for (int i = 0; i < 4; i++)
            s |= (uint32_t)channel[b->swizzle[i] < 6 ? b->swizzle[i] : 0] << 3 * i;
        tx[2] = (tx[2] & ~0xfffu) | s;
    }
    if (!b->sampler_explicit) { /* the compositor: coordinates in texels */
        g77_sampler(sm, G77_WRAP_CLAMP, b->linear_filter, 0);
    } else {
        static const uint8_t wrap[] = {G77_WRAP_REPEAT, G77_WRAP_CLAMP, G77_WRAP_MIRROR, G77_WRAP_BORDER,
                                       G77_WRAP_MIRROR_ONCE};
        g77_sampler_state(sm, wrap[b->wrap_s < 5 ? b->wrap_s : 1], wrap[b->wrap_t < 5 ? b->wrap_t : 1],
                          b->min_linear, b->mag_linear, b->border == 2, b->border >= 1, !b->texels);
        if (levels > 1) g77_sampler_levels(sm, b->mip_filter == 2, b->min_lod, b->max_lod);
        if (b->max_aniso > 1) g77_sampler_anisotropic(sm, b->max_aniso);
    }
    mf_job_add_bo(job, x->bo);
}

static uint64_t resources(struct mf_job *job, const struct mf_draw *d) {
    uint32_t table, buffers, attributes = 0;
    const struct mf_render_pipeline *p = d->pipeline;
    uint32_t count = d->ubos ? d->ubo_count : 8;
    while (count && !(d->ubos ? d->ubos[count - 1] : d->ubo_bo[count - 1]))
        count--;
    uint32_t slots = 1;
    for (uint32_t i = 0; i < p->num_vattrs; i++)
        if (d->attr_vb[i] >= slots && d->attr_vb[i] < MF_MAX_VBS) slots = d->attr_vb[i] + 1u;
    const uint32_t vertex = d->ubos ? count : VERTEX_BUFFER, all = vertex + slots;
    uint32_t *b = take(&job->indirect, all * 32, 64, &buffers);
    for (uint32_t i = 0; i < count; i++) {
        struct mf_bo *bo = d->ubos ? d->ubos[i] : d->ubo_bo[i];
        if (!bo) continue;
        const uint32_t at = d->ubos ? d->ubo_offsets[i] : d->ubo_offset[i];
        g77_buffer(b + 8 * i, bo->offset + at, bytes_behind(bo, at));
        mf_job_add_bo(job, bo);
    }
    for (uint32_t i = 0; vertex + i < all; i++) {
        const struct mf_vertex_buffer *v = i ? &d->extra_vbs[i - 1] : &d->vb;
        if (!v->bo) continue;
        g77_buffer(b + 8 * (vertex + i), v->bo->offset + v->offset, bytes_behind(v->bo, v->offset));
        mf_job_add_bo(job, v->bo);
    }
    if (p->num_vattrs) {
        uint32_t *a = take(&job->indirect, p->num_vattrs * 32, 64, &attributes);
        for (uint32_t i = 0; i < p->num_vattrs; i++) {
            const uint32_t slot = d->attr_vb[i] < slots ? d->attr_vb[i] : 0;
            const struct mf_vertex_buffer *v = slot ? &d->extra_vbs[slot - 1] : &d->vb;
            const bool constant = d->attr_divisor[i] == MF_DIVISOR_CONSTANT;
            const uint32_t stride = constant ? 0 : v->stride;
            /* the hardware's instances begin at 0 */
            const uint32_t at = d->attr_offsets[i] + (d->attr_divisor[i] ? d->first_instance * stride : 0);
            g77_attribute(a + 8 * i, mfv9_attribute_format(d->attr_type[i], p->vattr_components[i]), at,
                          stride, A2M_TABLE_BUFFER, vertex + slot);
            if (d->attr_divisor[i]) g77_attribute_per_instance(a + 8 * i, constant ? 1 : d->attr_divisor[i]);
        }
    }
    uint32_t textures = 0, samplers = 0, planes;
    if (d->num_textures) {
        uint32_t *tx = take(&job->indirect, d->num_textures * 32, 64, &textures);
        uint32_t *sm = take(&job->indirect, d->num_textures * 32, 64, &samplers);
        for (uint32_t i = 0; i < d->num_textures; i++) {
            const struct mf_surface *x = d->textures[i].surface;
            const uint32_t n = planes_of(x), next = job->indirect.bo->offset + ((offset(&job->indirect) + 63) & ~63u);
            uint32_t *pl = NULL;
            if (n < 16 || !(planes = known_planes(job, x, next))) pl = take(&job->indirect, n * 32, 64, &planes);
            if (job->failed) return 0;
            texture(job, &d->textures[i], tx + 8 * i, pl, planes, sm + 8 * i);
        }
    }
    uint32_t *t = take(&job->indirect, A2M_TABLE_SLOTS * 16, 64, &table);
    if (d->num_textures) {
        g77_resource(t + 4 * A2M_TABLE_TEXTURE, textures, d->num_textures * 32);
        g77_resource(t + 4 * A2M_TABLE_SAMPLER, samplers, d->num_textures * 32);
    }
    g77_resource(t + 4 * A2M_TABLE_BUFFER, buffers, all * 32);
    g77_resource(t + 4 * A2M_TABLE_STORAGE, buffers,
                 all * 32); /* the same numbers, for loads that are not constant */
    if (attributes) g77_resource(t + 4 * A2M_TABLE_ATTR, attributes, p->num_vattrs * 32);
    return table | A2M_TABLE_SLOTS;
}

/* ---- depth and stencil ------------------------------------------------------------------------------- */
void mf_job_set_zs_targets(struct mf_job *job, const struct mf_zs_target targets[2], enum mf_format format,
                           float clear_depth, uint8_t clear_stencil) {
    (void)format; /* 32-bit float in the tile buffer, whatever it is called */
    job->has_zs = true;
    job->clear_depth = clear_depth;
    job->clear_stencil = clear_stencil;
    for (int i = 0; i < 2; i++) {
        const struct mf_surface *s = &targets[i].surf;
        job->zs[i] = targets[i];
        if (!s->bo) continue;
        if ((s->format != (i ? MF_FORMAT_S8 : MF_FORMAT_D32F) && (i || s->format != MF_FORMAT_D16)) ||
            ((s->bo->offset + s->offset) | s->stride) & 63 || s->width < job->width ||
            s->height < job->height)
            job->failed = true;
        else
            mf_job_add_bo(job, s->bo);
    }
}
static bool
zs_cleared(const struct mf_job *job) { /* memory gets the clear value, also where nothing is drawn */
    for (int i = 0; i < 2; i++)
        if (job->has_zs && job->zs[i].surf.bo && job->zs[i].store && !job->zs[i].load) return true;
    return false;
}

static struct g77_stencil_face stencil_face(const struct mf_stencil_face *f) {
    static const uint8_t op[8] = {[MF_STENCIL_ZERO] = G77_STENCIL_ZERO,
                                  [MF_STENCIL_KEEP] = G77_STENCIL_KEEP,
                                  [MF_STENCIL_REPLACE] = G77_STENCIL_REPLACE,
                                  [MF_STENCIL_INCR] = G77_STENCIL_INCREMENT,
                                  [MF_STENCIL_DECR] = G77_STENCIL_DECREMENT,
                                  [MF_STENCIL_INVERT] = G77_STENCIL_INVERT,
                                  [MF_STENCIL_INCWRAP] = G77_STENCIL_INCREMENT_WRAP,
                                  [MF_STENCIL_DECWRAP] = G77_STENCIL_DECREMENT_WRAP};
    return (struct g77_stencil_face){.function = f->func,
                                     .fail = op[f->fail_op & 7],
                                     .depth_fail = op[f->depth_fail_op & 7],
                                     .pass = op[f->pass_op & 7],
                                     .write_mask = f->write_mask,
                                     .compare_mask = f->compare_mask,
                                     .reference = f->ref};
}
/* The depth and stencil of a draw, and when its test comes: before the shader if that changes nothing. */
static void depth_state(const struct mf_job *job, const struct mf_draw *d, const struct a2m_program *fs,
                        uint32_t *w, struct g77_draw *g) {
    const bool depth = job->has_zs && d->depth_enable, stencil = job->has_zs && d->stencil_enable;
    const bool bias = depth && d->depth_bias_enable;
    const struct g77_depth_state s = {
        .function = depth ? d->depth_func : 7,
        .write = depth && d->depth_write,
        /* also where no depth is tested or kept: the GPU waits for what the shader sends, and never ends */
        .from_shader = (fs->late & A2M_WRITES_DEPTH) != 0,
        .no_clip = d->depth_clamp,
        .bias = bias,
        .bias_units = bias ? d->depth_bias_units : 0,
        .bias_slope = bias ? d->depth_bias_factor : 0,
        .bias_clamp = bias ? d->depth_bias_limit : 0,
        .stencil = stencil,
        .stencil_from_shader = (fs->late & A2M_WRITES_STENCIL) != 0,
        .front = stencil_face(&d->stencil_front),
        .back = stencil_face(d->stencil_two_sided ? &d->stencil_back : &d->stencil_front)};
    g77_depth_state(w, &s);
    /* counting is as writing depth: at the test, and after the shader if that may drop pixels */
    const bool tests = depth || stencil || g->count, writes = s.write || stencil || g->count;
    const bool emits = fs->late & (A2M_WRITES_DEPTH | A2M_WRITES_STENCIL);
    const unsigned early = tests ? G77_EARLY : G77_AS_IT_LIKES;
    g->kill = emits || fs->late & A2M_WRITES_MEMORY ? G77_LATE : early;
    g->update = emits || ((fs->can_discard || g->alpha_to_coverage) && writes) ? G77_LATE : early;
    g->keep = (fs->late & A2M_WRITES_MEMORY) != 0;
    g->no_depth_clip = d->depth_clamp;
    if (fs->late & ~A2M_PER_SAMPLE) g->opaque = 0;
}

/* Another heap for a job that is not submitted yet: only its end says where the heap is. */
static bool change_heap(struct mf_job *job, uint32_t bytes, bool more) {
    const bool lent = job->pool && heap_lent() && bytes > HEAP_OWN;
    struct mf_bo *old = job->tile_alloc, *bo = NULL;
    if (lent)
        bo = heap_borrow(job->dev, bytes, more);
    else if (more) {
        /* the pool keeps it: one step, not two */
        if (job->pool && heap_lent()) bo = heap_new(job->dev, HEAP_OWN);
        if (!bo) bo = heap_new(job->dev, bytes);
    }
    if (!bo) return false;
    for (uint32_t i = 0; i < job->bo_count; i++)
        if (job->bos[i] == old) job->bos[i] = bo;
    const uint32_t count = job->bo_count;
    memset(job->bo_places, 0, sizeof(job->bo_places));
    for (job->bo_count = 0; job->bo_count < count;)
        append_bo(job, job->bos[job->bo_count]);
    job->tile_alloc = bo;
    if (job->pool) job->pool->tile_alloc = bo;
    if (!lent)
        mf_bo_destroy(job->dev, old);
    else if (heap_is_large(old))
        shelf_put(job->dev, old); /* this job has not run, so nobody uses it */
    else
        job->pool->heap_own = old;
    return true;
}
/* A size that the kernel had no memory for is not asked for again soon: it would try hard each time. */
static _Atomic uint32_t refused_bytes;
static _Atomic uint64_t refused_until;
void mf_heap_ask_again(void) {
    refused_bytes = 0;
}
bool mf_heap_wait_for(const struct mf_job *job, uint64_t count) {
    const uint32_t bytes = mfv9_heap_size(job->heap_used + count);
    if (!job->pool || !heap_lent() || bytes <= HEAP_OWN || bytes <= heap_bytes(job->tile_alloc)) return false;
    bool there = false;
    uint64_t idle = 0;
    pthread_mutex_lock(&shelf_lock);
    for (unsigned i = 0; i < HEAP_SHELF; i++)
        if (shelf[i].bo) there |= heap_bytes(shelf[i].bo) >= bytes, idle += shelf[i].bo->size;
    pthread_mutex_unlock(&shelf_lock);
    return !there && large_total - idle + bytes > heap_limit();
}
uint64_t mf_job_heap(struct mf_job *job, uint64_t count, bool less) {
    const uint32_t have = heap_bytes(job->tile_alloc);
    job->heap_refused = 0;
    if (have / 2 >= job->heap_used + count) return have / 2 - job->heap_used;
    uint32_t bytes = mfv9_heap_size(job->heap_used + count);
    if (!bytes && less) bytes = 2 * MFV9_HEAP_SHARED; /* parts of a draw */
    for (; bytes > have; bytes = mfv9_heap_smaller(bytes)) {
        const bool known = refused_bytes && bytes >= refused_bytes && mf_perf_now_ns() < refused_until;
        if (change_heap(job, bytes, !known)) return heap_bytes(job->tile_alloc) / 2 - job->heap_used;
        if (!known) {
            refused_bytes = bytes, refused_until = mf_perf_now_ns() + 5000000000ull;
        }
        if (!job->heap_refused) job->heap_refused = bytes, job->heap_asked = !known;
        if (!less) break;
    }
    return have / 2 > job->heap_used ? have / 2 - job->heap_used : 0;
}
#define REFUSE(...) return snprintf(job->why, sizeof(job->why), __VA_ARGS__), false

bool mf_job_draw(struct mf_job *job, const struct mf_draw *d) {
    /* Nothing rasterized: the vertex shader runs for what it stores, once for each vertex. So they are points, which one
     * pixel may have, and there they change nothing. */
    struct mf_draw stores;
    if (d->discard) {
        stores = *d;
        stores.prim_type = MF_PRIM_POINTS;
        stores.primitive_restart = stores.depth_enable = stores.stencil_enable = false;
        d = &stores;
    }
    const struct mf_render_pipeline *p = d->pipeline;
    const uint32_t targets = mfv9_targets(job);
    if (job->failed || !p->vs.bo || !p->fs.bo)
        REFUSE("job failed %d, shaders %d %d", job->failed, !!p->vs.bo, !!p->fs.bo);
    if (mfv9_program(&p->fs)->samples4 != job->msaa) REFUSE("shader for %d samples", job->msaa ? 1 : 4);
    const bool line = d->prim_type == MF_PRIM_LINES || d->prim_type == MF_PRIM_LINE_STRIP;
    const bool point = d->prim_type == MF_PRIM_POINTS;
    /* Not there: triangles drawn as lines or fans. */
    if (d->depth_bounds_enable || d->wireframe ||
        (d->prim_type > MF_PRIM_TRIANGLE_STRIP && !line && !point) ||
        d->num_textures > MF_MAX_DRAW_TEXTURES || p->num_vattrs > MF_MAX_ATTRS ||
        (d->index_bo && d->index_type > MF_INDEX_U32))
        REFUSE("bounds %d lines %d primitive %d textures %u attributes %u", d->depth_bounds_enable,
               d->wireframe, d->prim_type, d->num_textures, p->num_vattrs);

    /* pixels it can touch */
    const float right = d->vp_x + d->vp_w, bottom = d->vp_y + d->vp_h; /* OpenGL's viewports are upside down */
    uint32_t x0 = clip(floorf(fminf(d->vp_x, right)), job->width),
             y0 = clip(floorf(fminf(d->vp_y, bottom)), job->height);
    uint32_t x1 = clip(ceilf(fmaxf(d->vp_x, right)), job->width),
             y1 = clip(ceilf(fmaxf(d->vp_y, bottom)), job->height);
    if (d->has_scissor) {
        if (d->sc_x0 > x0) x0 = d->sc_x0;
        if (d->sc_y0 > y0) y0 = d->sc_y0;
        if (d->sc_x1 < x1) x1 = d->sc_x1;
        if (d->sc_y1 < y1) y1 = d->sc_y1;
    }
    if (d->discard) x0 = y0 = 0, x1 = y1 = 1;
    const uint32_t instances = d->instance_count ? d->instance_count : 1;
    const uint64_t heap = mf_draw_heap(d);
    if (mf_job_heap(job, heap, false) < heap) {
        if (job->heap_refused)
            REFUSE("no memory for a tiler heap of %u MB (%u vertices, %u instances)", job->heap_refused >> 20,
                   d->vertex_count, instances);
        REFUSE("%u vertices, %u instances need a tiler heap of %llu MB, the largest has %u", d->vertex_count,
               instances, (unsigned long long)((2 * (job->heap_used + heap)) >> 20), MFV9_HEAP_MOST >> 20);
    }
    job->draw_count++;
    if (x0 >= x1 || y0 >= y1 || !d->vertex_count) return true;
    if (!offset(&job->bcl)) job->provoking_last = d->provoking_last;
    if (job->provoking_last != d->provoking_last) REFUSE("two provoking vertices in a job");

    /* blending, and the shader that goes with it */
    const struct mf_shader *fs = &p->fs;
    uint32_t blend_va, *blend = NULL;
    bool opaque = targets != 0;
    struct mfv9_blend in_shader[MF_MAX_RTS];
    uint32_t blends = 0;
    struct {
        uint32_t equation;
        bool reads, opaque, off;
    } eq[MF_MAX_RTS];
    for (uint32_t i = 0; i < targets; i++) {
        eq[i].off = !mfv9_target(job, i)->bo || d->discard; /* no attachment here */
        if (eq[i].off) {
            opaque = false;
            continue;
        }
        const struct mfv9_format f = mfv9_format(mfv9_target(job, i)->format);
        struct mfv9_blend b = {.mask = i ? 15 : ~d->write_disable & 15,
                               .enable = p->blend_enable && !i && !f.raw,
                               .src = {1, 1},
                               .dst = {7, 7}};
        if (d->blend_custom)
            b = (struct mfv9_blend){.func = {d->blend_mode_rgb, d->blend_mode_a},
                                    .src = {d->blend_src_rgb, d->blend_src_a},
                                    .dst = {d->blend_dst_rgb, d->blend_dst_a},
                                    .mask = b.mask,
                                    .enable = b.enable};
        if (d->rt)
            b = (struct mfv9_blend){.func = {d->rt[i].mode_rgb, d->rt[i].mode_a},
                                    .src = {d->rt[i].src_rgb, d->rt[i].src_a},
                                    .dst = {d->rt[i].dst_rgb, d->rt[i].dst_a},
                                    .mask = d->rt[i].write_mask,
                                    .enable = d->rt[i].blend && !f.raw};
        if (f.raw && d->rt && b.mask) b.mask = 15; /* its bits are the shader's business */
        if (d->logic_op && d->logic_op != 3 /* copy */ && !f.raw) b.logic_op = d->logic_op, b.enable = false;
        const bool is_float = f.internal == G77_INTERNAL_RGBA16F;
        if ((f.bits && !f.raw && b.mask && (b.enable || b.logic_op || b.mask != 15)) ||
            !mfv9_blend_equation(&b, is_float, &eq[i].equation, &eq[i].reads, &eq[i].opaque)) {
            in_shader[i] = b;
            if (b.mask && i < mfv9_program(&p->fs)->targets) blends |= 1u << i;
            eq[i].equation = G77_BLEND_REPLACE;
            eq[i].reads = false;
            eq[i].opaque = true;
        }
        /* with a second target that only the last draw writes, the others do not have an output for it */
        eq[i].off = i >= mfv9_program(&p->fs)->targets || !b.mask;
        opaque = opaque && eq[i].opaque && !eq[i].off;
    }
    struct a2m_buffers fixed;
    _Static_assert(sizeof(fixed) == sizeof(d->fixed), "the same mask");
    memcpy(&fixed, d->fixed, sizeof(fixed));
    fs = mfv9_variant(job->dev, fs, blends, in_shader, d->ubos ? &fixed : NULL);
    const struct mf_shader *vs = mfv9_variant(job->dev, &p->vs, 0, NULL, d->ubos ? &fixed : NULL);
    if (!fs) REFUSE("no shader for this blending");
    const struct mfv9_program *vp = mfv9_program(vs), *fp = mfv9_program(fs);
    blend = take(&job->indirect, (targets ? targets : 1) * 16, 16, &blend_va);
    if (!targets) g77_blend_off(blend);
    for (uint32_t i = 0; i < targets; i++) {
        const struct mfv9_format f = mfv9_format(mfv9_target(job, i)->format);
        if (eq[i].off)
            g77_blend_off(blend + 4 * i);
        else
            g77_blend(blend + 4 * i, i, eq[i].equation, eq[i].reads, eq[i].opaque, f.tile_format, f.srgb);
    }

    struct draw_state s = {.job = job, .draw = d};
    uint32_t va, depth;
    s.resources = resources(job, d);
    uint32_t *storage = take(&job->indirect, 32, 64, &va);
    g77_no_local_storage(storage);
    const uint32_t per_thread = vp->p.tls_size > fp->p.tls_size
                                    ? vp->p.tls_size
                                    : fp->p.tls_size; /* a thread runs one of them at a time */
    if (per_thread) {
        struct mf_bo *stack = mfv9_stack(job->dev, per_thread, storage);
        if (!stack) return false;
        mf_job_add_bo(job, stack);
    }
    s.storage = va;
    uint32_t *depth_words = take(&job->indirect, 32, 32, &depth);
    const float far = d->vp_zmin == 0 && d->vp_zmax == 0 ? 1.0f : d->vp_zmax; /* as in environment() */
    const float near = d->opengl_depth ? 2 * d->vp_zmin - far : d->vp_zmin;
    /* All depths of such a range are the same, but for the rounding: nothing can be told to be outside. */
    const bool flat = !d->depth_clamp && fabsf(far - near) < 37.7e-6f;
    struct g77_draw g = {
        .mode = point                                ? G77_POINTS
                : d->prim_type == MF_PRIM_LINES      ? G77_LINES
                : d->prim_type == MF_PRIM_LINE_STRIP ? G77_LINE_STRIP
                : d->prim_type == MF_PRIM_TRIANGLES  ? G77_TRIANGLES
                                                     : G77_TRIANGLE_STRIP,
        .first = d->first_vertex,
        .vertices = d->vertex_count,
        .instances = instances,
        .restart = d->primitive_restart,
        .cull_front = !line && !point && d->cull_mode == MF_CULL_FRONT, /* these have no back */
        .cull_back = !line && !point && d->cull_mode == MF_CULL_BACK,
        .front_ccw = d->front_ccw,
        .varying_bytes = vp->varying_bytes,
        .point_size = point && vp->points,
        .size = point ? d->point_size : line ? d->line_width : 0,
        .samples_off = d->samples_off,
        .z0 = flat ? 0 : fmaxf(fminf(near, far), 0),
        .z1 = flat ? 1 : fminf(fmaxf(near, far), 1),
        .x0 = x0,
        .y0 = y0,
        .x1 = x1 - 1,
        .y1 = y1 - 1,
        .depth_stencil = depth,
        .blend = blend_va,
        .targets = targets ? targets : 1,
        .opaque = opaque && !fp->p.reads_tile,
        .discards = fp->p.can_discard,
        .samples4 = job->msaa,
        .per_sample = (fp->p.late & A2M_PER_SAMPLE) != 0,
        .alpha_to_coverage = mfv9_program(&p->fs)->alpha_to_coverage,
        .count = job->count_bo && !d->discard ? job->count_bo->offset + job->count_offset : 0,
        /* .tiler: mf_job_end */
    };
    depth_state(job, d, &fp->p, depth_words, &g);
    if (d->index_bo) {
        const uint32_t size = d->index_type == MF_INDEX_U32 ? 4 : 2;
        g.index_type = d->index_type == MF_INDEX_U32 ? 3 : 2;
        g.base_vertex = d->base_vertex;
        g.indices = d->index_bo->offset + d->index_offset + (uint64_t)d->first_vertex * size;
        mf_job_add_bo(job, d->index_bo);
    }
    if (!environment(&s, &g.position, vs, false) || !environment(&s, &g.fragment, fs, false))
        return false;
    if (vp->varying_bytes) {
        g.varying = g.position;
        g.varying.shader = vp->varying_program_va;
    }
    job->heap_used += heap;
    job->heap_count +=
        mfv9_heap_count(heap_mode(), d->index_bo != NULL, d->vertex_count, instances, vp->varying_bytes);
    mf_job_add_bo(job, vs->bo);
    mf_job_add_bo(job, fs->bo);
    uint32_t *j = take(&job->bcl, G77_MALLOC_VERTEX_WORDS * 4, G77_JOB_ALIGN, &va);
    g77_malloc_vertex(j, &g);
    if (mfv9_edge("norotate")) j[8] &= ~(1u << 15);
    if (mfv9_edge("box")) j[32] |= 1u << 23; /* scissor to bounding box */
    if (mfv9_edge("nokill")) j[32] &= ~3u;   /* no forward pixel kill, either way */

    struct mf_rect bb = {(int)job->bb_x0, (int)job->bb_y0, (int)job->bb_x1, (int)job->bb_y1};
    job->last_clip = (struct mf_rect){(int)x0, (int)y0, (int)x1, (int)y1};
    rect_add(&bb, &job->last_clip);
    job->bb_x0 = (uint32_t)bb.x0, job->bb_y0 = (uint32_t)bb.y0;
    job->bb_x1 = (uint32_t)bb.x1, job->bb_y1 = (uint32_t)bb.y1;
    return !job->failed;
}

/* ---- jobs from jobs ---------------------------------------------------------------------------------- */
static bool same_target(const struct mf_surface *a, const struct mf_surface *b) {
    return a->bo->handle == b->bo->handle && a->bo->offset == b->bo->offset && a->offset == b->offset &&
           a->format == b->format && a->stride == b->stride && a->width == b->width && a->height == b->height;
}

bool mf_job_append(struct mf_job *dst, const struct mf_job *src) {
    if (dst->failed || src->failed || dst->general || src->general || dst->color1_store ||
        (dst->has_color1 && !dst->color1_out) || (src->has_color1 != dst->has_color1) ||
        !same_target(&dst->color, &src->color))
        return false;
    const uint32_t bytes = offset(&src->bcl);
    if (!src->draw_count) return true;
    struct mf_bo *fresh[MF_MAX_JOB_BOS];
    uint32_t nfresh = 0;
    src->indirect_bo->used = offset(&src->indirect); /* the draws go on using it */
    for (uint32_t i = 0; i < src->bo_count; i++) {
        struct mf_bo *bo = src->bos[i];
        bool have = bo == src->bcl_bo || bo == src->rcl_bo || bo == src->tile_alloc;
        if (!have && mfv9_job_find(dst, bo) < 0) fresh[nfresh++] = bo;
    }
    if (dst->bo_count + nfresh > mf_job_bos(dst->dev) || !mf_job_has_room(dst, bytes + 1024, 4096) ||
        dst->heap_used + src->heap_used > MFV9_HEAP_SHARED ||
        mf_job_heap(dst, src->heap_used, false) < src->heap_used)
        return false;
    for (uint32_t i = 0; i < src->bo_count;
         i++) { /* known ones: a CPU write either job knows of, the larger size */
        struct mf_bo *bo = src->bos[i];
        if (bo == src->bcl_bo || bo == src->rcl_bo || bo == src->tile_alloc) continue;
        const int k = mfv9_job_find(dst, bo);
        if (k < 0) continue;
        struct mf_bo *have = dst->bos[k];
        if (!bo->no_sync) have->no_sync = false;
        if (bo->size != ~0u && (have->size == ~0u || bo->size > have->size)) have->size = bo->size;
    }
    for (uint32_t i = 0; i < nfresh; i++)
        append_bo(dst, fresh[i]);
    if (bytes) {
        uint32_t va;
        uint32_t *to = take(&dst->bcl, bytes, G77_JOB_ALIGN, &va);
        memcpy(to, src->bcl.base, bytes);
    }
    const struct mf_rect r = {(int)src->bb_x0, (int)src->bb_y0, (int)src->bb_x1, (int)src->bb_y1};
    struct mf_rect bb = {(int)dst->bb_x0, (int)dst->bb_y0, (int)dst->bb_x1, (int)dst->bb_y1};
    if (r.x1 > r.x0 && r.y1 > r.y0) rect_add(&bb, &r);
    dst->bb_x0 = (uint32_t)bb.x0, dst->bb_y0 = (uint32_t)bb.y0;
    dst->bb_x1 = (uint32_t)bb.x1, dst->bb_y1 = (uint32_t)bb.y1;
    if (dst->tile_cover) {
        const bool known = src->tile_cover && src->cover_draws == src->draw_count;
        const struct mf_rect *c = known ? &src->store_bounds : &r;
        if (c->x1 > c->x0 && c->y1 > c->y0) rect_add(&dst->store_bounds, c);
        dst->cover_draws += src->draw_count;
    }
    dst->draw_count += src->draw_count;
    dst->heap_used += src->heap_used;
    dst->heap_count += src->heap_count;
    return true;
}

/* The snapshot has the target's own pitch: columns stay apart, and the memory for it is the size of the
 * target. mask[0..3] hold the rectangle. */
bool mf_job_snapshot_plan(const struct mf_job *job, const struct mf_rect *rects, uint32_t n,
                          struct mf_snapshot *plan) {
    memset(plan, 0, sizeof(*plan));
    if (job->failed || job->general || job->load != MF_LOAD_LOAD || !job->render_bbox_only ||
        (job->has_color1 && !job->color1_out) || job->color1_store)
        return false;
    struct mf_rect all = {0}, r;
    for (uint32_t i = 0; i < n; i++)
        if (rect_clip(job, &rects[i], &r)) rect_add(&all, &r);
    if (all.x1 <= all.x0 || all.y1 <= all.y0) return true;
    plan->mask[0] = (uint32_t)all.x0 & ~15u;
    plan->mask[1] = (uint32_t)all.y0 & ~15u;
    plan->mask[2] = (uint32_t)all.x1;
    plan->mask[3] = (uint32_t)all.y1;
    plan->supertiles = 1;
    plan->pitch = job->color.stride;
    plan->size = job->color.stride * ((job->height + 15) & ~15u);
    plan->px = (uint64_t)(all.x1 - all.x0) * (uint64_t)(all.y1 - all.y0);
    const struct mf_rect e = extent(job);
    plan->drawn = job->draw_count && e.x0 < all.x1 && all.x0 < e.x1 && e.y0 < all.y1 && all.y0 < e.y1;
    return true;
}
bool mf_job_snapshot(struct mf_job *snap, const struct mf_job *job, const struct mf_snapshot *plan,
                     struct mf_bo *to) {
    if (!plan->pitch || to->size < plan->size || !plan->supertiles || snap->draw_count ||
        !mf_job_append(snap, job))
        return false;
    mf_job_add_bo(snap, to);
    snap->store_to = snap->color;
    snap->store_to.bo = to;
    snap->store_to.offset = 0;
    snap->has_store_to = snap->tile_cover = snap->render_bbox_only = true;
    snap->store_bounds =
        (struct mf_rect){(int)plan->mask[0], (int)plan->mask[1], (int)plan->mask[2], (int)plan->mask[3]};
    snap->cover_draws = snap->draw_count;
    return !snap->failed;
}

/* ---- end --------------------------------------------------------------------------------------------- */
static uint32_t half(double f) {
    union {
        __fp16 h;
        uint16_t u;
    } v = {.h = (__fp16)f};
    return v.u;
}
/* the clear value as the tile buffer holds it */
static void clear_words(enum mf_format format, const struct mfv9_format *f, const double c[4],
                        uint32_t w[4]) {
    if (f->bits || f->internal == G77_INTERNAL_RG11B10F) return mfv9_clear_bits(format, c, w);
    if (f->internal == G77_INTERNAL_RGBA16F) {
        w[0] = half(c[0]) | half(c[1]) << 16;
        w[1] = half(c[2]) | half(c[3]) << 16;
        w[2] = w[0];
        w[3] = w[1];
        return;
    }
    uint32_t v = 0;
    if (f->internal == G77_INTERNAL_R16F || f->internal == G77_INTERNAL_RG16F) {
        v = half(c[0]) | (f->internal == G77_INTERNAL_RG16F ? half(c[1]) << 16 : 0);
    } else {
        const bool ten = f->internal == G77_INTERNAL_RGB10A2;
        for (int i = 0; i < 4; i++) {
            double x = c[i] > 0 ? c[i] < 1 ? c[i] : 1 : 0;
            if (f->srgb && i < 3) x = x <= 0.0031308 ? x * 12.92 : 1.055 * pow(x, 1 / 2.4) - 0.055;
            v |= (uint32_t)(x * (ten ? i < 3 ? 1023 : 3 : 255) + 0.5) << (ten ? 10 : 8) * i;
        }
    }
    if (f->tile_bytes == 1) v = (v & 0xff) * 0x01010101u;
    if (f->tile_bytes == 2) v = (v & 0xffff) * 0x00010001u;
    w[0] = w[1] = w[2] = w[3] = v;
}

/* A picture for the shader that loads a tile. With 4 samples it is 4, one behind the other in the space for V3D's order (a picture
 * twice as wide and high): half its stride is the stride of one. 'rows': of a sample. Room for 4 planes at 'p'. */
static void loaded_picture(const struct mf_job *job, const struct mf_surface *c, uint32_t rows,
                           uint32_t width, uint32_t height, const struct mfv9_format *f, uint32_t *p,
                           uint32_t planes, uint32_t *t) {
    const uint32_t stride = job->msaa ? c->stride / 2 : c->stride;
    for (uint32_t s = 0; s < (job->msaa ? 4u : 1u); s++)
        g77_plane_linear(p + 8 * s, c->bo->offset + c->offset + s * stride * rows, stride, rows, f->clump);
    g77_texture_2d(t, width, height, f->texture, planes);
    if (job->msaa) g77_texture_layers(t, 4);
}
/* the draw that puts the old contents into a tile; 0: failed */
static bool preload(struct mf_job *job, uint32_t targets, const struct mfv9_format *f, uint32_t loaded,
                    uint32_t *draw) {
    /* What the tile buffer holds as bits goes there as such: whole numbers of that size. */
    static const enum mf_format same[] = {MF_FORMAT_R8_UINT, MF_FORMAT_R16_UINT, MF_FORMAT_R32_UINT,
                                          MF_FORMAT_RG32_UINT, MF_FORMAT_RGBA32_UINT};
    struct mfv9_format as[MF_MAX_RTS];
    uint32_t
        raw = 0,
        from[MF_MAX_RTS]; /* the shader reads as many pictures as there are targets: in a gap one that is there */
    for (uint32_t i = 0; i < targets; i++) {
        from[i] = mfv9_target(job, i)->bo ? i : (uint32_t)__builtin_ctz(loaded);
        as[i] = f[from[i]].bits ? mfv9_format(same[f[from[i]].clump]) : f[from[i]];
        raw |= (uint32_t)as[i].bits << i;
    }
    const struct mf_shader *sh = mfv9_preload_shader(job->dev, targets, raw, job->msaa);
    if (!sh) return false;
    const struct mfv9_program *g = mfv9_program(sh);
    uint32_t planes, textures, samplers, table, storage, blend, depth, fau = 0;
    uint32_t *p = take(&job->rcl, targets * 4 * 32, 64, &planes);
    uint32_t *t = take(&job->rcl, targets * 32, 64, &textures);
    uint32_t *b = take(&job->rcl, targets * 16, 16, &blend);
    for (uint32_t i = 0; i < targets; i++) {
        const struct mf_surface *c = mfv9_target(job, from[i]);
        loaded_picture(job, c, c->height, c->width, c->height, &as[i], p + 32 * i, planes + 128 * i,
                       t + 8 * i);
        if (loaded >> i & 1)
            g77_blend(b + 4 * i, i, G77_BLEND_REPLACE, 0, 1, as[i].tile_format, as[i].srgb);
        else
            g77_blend_off(b + 4 * i);
    }
    g77_sampler(take(&job->rcl, 32, 32, &samplers), G77_WRAP_CLAMP, 0, 0);
    uint32_t *r = take(&job->rcl, A2M_TABLE_SLOTS * 16, 64, &table);
    g77_resource(r + 4 * A2M_TABLE_SAMPLER, samplers, 32);
    g77_resource(r + 4 * A2M_TABLE_TEXTURE, textures, targets * 32);
    g77_no_local_storage(take(&job->rcl, 32, 64, &storage));
    g77_no_depth(take(&job->rcl, 32, 32, &depth));
    if (g->p.fau_words)
        memcpy(take(&job->rcl, (g->p.fau_words * 4 + 7) & ~7u, 64, &fau), g->p.fau, g->p.fau_words * 4);
    const struct g77_shader_env e = {.resources = table | A2M_TABLE_SLOTS,
                                     .shader = g->program_va,
                                     .thread_storage = storage,
                                     .fau = fau,
                                     .fau_count = (g->p.fau_words + 1) / 2};
    g77_preload_draw(draw, targets, blend, depth, &e);
    if (job->msaa) g77_preload_samples(draw);
    mf_job_add_bo(job, sh->bo);
    return true;
}
/* the draw that averages samples in these targets */
static bool average(struct mf_job *job, uint32_t targets, const struct mfv9_format *f, uint32_t which,
                    uint32_t *draw) {
    const struct mf_shader *sh = mfv9_average_shader(job->dev, which);
    if (!sh) return false;
    const struct mfv9_program *g = mfv9_program(sh);
    uint32_t table, storage, blend, depth, fau = 0;
    uint32_t *b = take(&job->rcl, targets * 16, 16, &blend);
    for (uint32_t i = 0; i < targets; i++) {
        if (which >> i & 1)
            g77_blend(b + 4 * i, i, G77_BLEND_REPLACE, 0, 1, f[i].tile_format, 0);
        else
            g77_blend_off(b + 4 * i);
    }
    take(&job->rcl, A2M_TABLE_SLOTS * 16, 64, &table); /* empty */
    g77_no_local_storage(take(&job->rcl, 32, 64, &storage));
    g77_no_depth(take(&job->rcl, 32, 32, &depth));
    if (g->p.fau_words) {
        uint32_t *w = take(&job->rcl, (g->p.fau_words * 4 + 7) & ~7u, 64, &fau);
        memcpy(w, g->p.fau, g->p.fau_words * 4);
        for (uint32_t i = 0; i < g->p.sysval_words; i++)
            w[A2M_SYS_RT_CONVERSION + i] = i < targets ? f[i].tile_format : 0;
    }
    const struct g77_shader_env e = {.resources = table | A2M_TABLE_SLOTS,
                                     .shader = g->program_va,
                                     .thread_storage = storage,
                                     .fau = fau,
                                     .fau_count = (g->p.fau_words + 1) / 2};
    g77_average_draw(draw, targets, blend, depth, &e);
    mf_job_add_bo(job, sh->bo);
    return true;
}
/* the same for depth and stencil: read as integers, written through the shader */
static bool preload_depth(struct mf_job *job, bool load_z, bool load_s, uint32_t *draw) {
    const struct mf_shader *sh = mfv9_preload_depth_shader(job->dev, load_z, load_s, job->msaa,
                                                           job->zs[0].surf.format == MF_FORMAT_D16);
    if (!sh) return false;
    const struct mfv9_program *g = mfv9_program(sh);
    uint32_t planes, textures, samplers, table, storage, depth, fau = 0;
    uint32_t *p = take(&job->rcl, 2 * 4 * 32, 64, &planes), *t = take(&job->rcl, 2 * 32, 64, &textures);
    for (uint32_t i = 0; i < 2;
         i++) { /* one that is not loaded is not read either; its place holds the other */
        const bool have = i ? load_s : load_z;
        const struct mf_surface *c = &job->zs[have ? i : !i].surf;
        const struct mfv9_format f = mfv9_format(c->format == MF_FORMAT_S8    ? MF_FORMAT_R8_UINT
                                                 : c->format == MF_FORMAT_D16 ? MF_FORMAT_R16_UINT
                                                                              : MF_FORMAT_R32_UINT);
        loaded_picture(job, c, c->height, job->width, job->height, &f, p + 32 * i, planes + 128 * i,
                       t + 8 * i);
    }
    g77_sampler(take(&job->rcl, 32, 32, &samplers), G77_WRAP_CLAMP, 0, 0);
    uint32_t *r = take(&job->rcl, A2M_TABLE_SLOTS * 16, 64, &table);
    g77_resource(r + 4 * A2M_TABLE_SAMPLER, samplers, 32);
    g77_resource(r + 4 * A2M_TABLE_TEXTURE, textures, 2 * 32);
    g77_no_local_storage(take(&job->rcl, 32, 64, &storage));
    const struct g77_stencil_face all = {.function = 7,
                                         .fail = G77_STENCIL_REPLACE,
                                         .depth_fail = G77_STENCIL_REPLACE,
                                         .pass = G77_STENCIL_REPLACE,
                                         .write_mask = 0xff,
                                         .compare_mask = 0xff};
    const struct g77_depth_state s = {.function = 7,
                                      .write = load_z,
                                      .from_shader = load_z,
                                      .stencil = load_s,
                                      .stencil_from_shader = load_s,
                                      .front = all,
                                      .back = all};
    g77_depth_state(take(&job->rcl, 32, 32, &depth), &s);
    if (g->p.fau_words)
        memcpy(take(&job->rcl, (g->p.fau_words * 4 + 7) & ~7u, 64, &fau), g->p.fau, g->p.fau_words * 4);
    const struct g77_shader_env e = {.resources = table | A2M_TABLE_SLOTS,
                                     .shader = g->program_va,
                                     .thread_storage = storage,
                                     .fau = fau,
                                     .fau_count = (g->p.fau_words + 1) / 2};
    g77_preload_depth_draw(draw, depth, &e);
    if (job->msaa) g77_preload_samples(draw);
    mf_job_add_bo(job, sh->bo);
    return true;
}

/* does the job draw into this memory? What shaders store by themselves is not seen here: this is for counting only. */
static bool is_target(const struct mf_job *job, const struct mf_bo *bo) {
    const struct mf_bo *all[2 * MF_MAX_RTS + 5] = {job->tile_alloc,
                                                   job->has_store_to ? job->store_to.bo : NULL};
    uint32_t n = 2;
    for (uint32_t i = 0; i < mfv9_targets(job); i++) {
        all[n++] = mfv9_target(job, i)->bo;
        if (job->general) all[n++] = job->rt[i].resolve.bo;
    }
    for (uint32_t i = 0; job->has_zs && i < 2; i++)
        all[n++] = job->zs[i].surf.bo;
    for (uint32_t i = 0; i < n; i++)
        if (all[i] && (all[i] == bo || (bo->handle && all[i]->handle == bo->handle))) return true;
    return false;
}
bool mf_job_end(struct mf_job *job, struct mf_submit_cl *submit) {
    /* the lists are filled, and read, up to bo_handle_count */
    memset(submit, 0, offsetof(struct mf_submit_cl, bo_handles));
    memset(&submit->bo_handle_count, 0,
           offsetof(struct mf_submit_cl, bo_filled) - offsetof(struct mf_submit_cl, bo_handle_count));
    submit->prefer_userspace_sync = false;
    if (job->failed) return false;
    bool averages = false;
    for (uint32_t i = 0; job->general && i < job->nrt; i++)
        if (job->rt[i].resolve.bo) {
            if (job->rt[i].store) return false; /* two jobs' work: rp_split() */
            averages = true;
            mf_job_add_bo(job, job->rt[i].resolve.bo);
        }
    if (averages) job->render_bbox_only = false; /* all of the picture, drawn on or not */
    struct mf_rect r = extent(job);
    if (r.x1 <= r.x0 || r.y1 <= r.y0)
        r = (struct mf_rect){0, 0, 1, 1}; /* nothing drawn: one tile, left as it is */
    const uint32_t targets = mfv9_targets(job), draws = offset(&job->bcl) / (G77_MALLOC_VERTEX_WORDS * 4);
    struct mfv9_format f[MF_MAX_RTS];

    uint32_t heap, tiler = 0, samples, fbd, va;
    if (draws) {
        g77_tiler_heap(take(&job->rcl, G77_HEAP_WORDS * 4, 64, &heap), heap_at(job->tile_alloc),
                       heap_given(job));
        g77_tiler(take(&job->rcl, G77_TILER_WORDS * 4, 64, &tiler), job->width, job->height, 0xff, heap,
                  job->msaa, job->provoking_last);
    }
    g77_sample_table(take(&job->rcl, 256, 64, &samples), job->msaa);
    struct g77_target t[MF_MAX_RTS] = {0};
    uint32_t loaded = 0, ours = 0; /* ours: averages that the hardware cannot make */
    for (uint32_t i = 0; i < targets; i++) {
        const struct mf_surface *to = !i && job->has_store_to ? &job->store_to : mfv9_target(job, i);
        const struct mf_rt_target *rt = job->general ? &job->rt[i] : NULL;
        const enum mf_load_action load = rt ? rt->load : job->load;
        f[i] = mfv9_format(to->format);
        if (load == MF_LOAD_LOAD) loaded |= 1u << i;
        t[i] = (struct g77_target){
            .base = to->bo ? to->bo->offset + to->offset : 0,
            .row_stride = to->stride,
            .srgb = f[i].srgb,
            .internal = f[i].internal,
            .writeback = f[i].writeback,
            .swizzle = f[i].swizzle,
            .tile_bytes_per_pixel = f[i].tile_bytes,
            /* a general pass may leave what it has not drawn undefined: this is as cheap */
            .clear = rt ? load != MF_LOAD_LOAD : load == MF_LOAD_CLEAR,
            /* the twin of the picture is written by the last draw, or not at all */
            .discard = rt ? !rt->store : i && (job->has_store_to || (job->color1_out && !job->color1_store))};
        if (rt && rt->resolve.bo) {
            const struct mf_surface *a = &rt->resolve;
            t[i].base = a->bo->offset + a->offset, t[i].row_stride = a->stride, t[i].discard = 0;
            t[i].all_tiles = 1;
            if (f[i].no_average && job->msaa) ours |= 1u << i, t[i].first_sample = 1;
        } else if (job->msaa) {
            t[i].row_stride = to->stride / 2, t[i].surface_stride = to->stride / 2 * to->height;
        }
        /* A snapshot: tiles that no draw touches have to be copied as well. In its memory is an older one. */
        if (!i && job->has_store_to) t[i].all_tiles = 1;
        double c[4];
        for (int k = 0; k < 4; k++)
            c[k] = rt ? load == MF_LOAD_CLEAR ? rt->clear[k] : 0 : job->clear_color[k];
        clear_words(to->format, &f[i], c, t[i].clear_color);
    }
    if (!targets) { /* the hardware wants one */
        const struct mfv9_format any = mfv9_format(MF_FORMAT_RGBA8_UNORM);
        t[0] = (struct g77_target){.internal = any.internal,
                                   .writeback = any.writeback,
                                   .swizzle = any.swizzle,
                                   .tile_bytes_per_pixel = any.tile_bytes,
                                   .discard = 1};
    }
    uint32_t dcds = 0;
    uint32_t *dcd = NULL;
    const bool load_z = job->has_zs && job->zs[0].load && job->zs[0].surf.bo,
               load_s = job->has_zs && job->zs[1].load && job->zs[1].surf.bo;
    /* A tile without primitives is written with both or neither. If one has a new value, the old one of the other
     * must be there. */
    const bool all_tiles =
        (averages && loaded) || (job->has_store_to && loaded) ||
        (zs_cleared(job) && ((load_z && job->zs[0].store) || (load_s && job->zs[1].store)));
    if (ours || all_tiles || (draws && (loaded || load_z || load_s)))
        dcd = take(&job->rcl, 3 * G77_DRAW_WORDS * 4, 128, &dcds);
    if (loaded && dcd && !preload(job, job->color1_out ? 1 : targets, f, loaded, dcd)) return false;
    if ((load_z || load_s) && dcd && !preload_depth(job, load_z, load_s, dcd + G77_DRAW_WORDS)) return false;
    if (ours && !average(job, targets, f, ours, dcd + 2 * G77_DRAW_WORDS)) return false;
    struct g77_depth_target zs = {.clear_depth = job->clear_depth, .clear_stencil = job->clear_stencil};
    if (job->has_zs && job->zs[0].store && job->zs[0].surf.bo) {
        zs.depth = job->zs[0].surf.bo->offset + job->zs[0].surf.offset;
        zs.depth_stride = job->zs[0].surf.stride;
        zs.depth16 = job->zs[0].surf.format == MF_FORMAT_D16;
        zs.clean_depth = !job->zs[0].load;
        if (job->msaa) zs.depth_stride /= 2, zs.depth_surface = zs.depth_stride * job->zs[0].surf.height;
    }
    if (job->has_zs && job->zs[1].store && job->zs[1].surf.bo) {
        zs.stencil = job->zs[1].surf.bo->offset + job->zs[1].surf.offset;
        zs.stencil_stride = job->zs[1].surf.stride;
        zs.clean_stencil = !job->zs[1].load;
        if (job->msaa)
            zs.stencil_stride /= 2, zs.stencil_surface = zs.stencil_stride * job->zs[1].surf.height;
    }
    const struct g77_framebuffer fb = {
        .width = job->width,
        .height = job->height,
        .x0 = (uint32_t)r.x0 & ~15u,
        .y0 = (uint32_t)r.y0 & ~15u,
        .x1 =
            (((uint32_t)r.x1 + 15) & ~15u) < job->width ? (((uint32_t)r.x1 + 15) & ~15u) - 1 : job->width - 1,
        .y1 = (((uint32_t)r.y1 + 15) & ~15u) < job->height ? (((uint32_t)r.y1 + 15) & ~15u) - 1
                                                           : job->height - 1,
        .sample_table = samples,
        .tiler = tiler,
        .pre_frame_dcds = dcds,
        .average = !ours              ? 0
                   : draws && !loaded ? 1
                                      : 2, /* a tile that is only cleared has 4 equal samples */
        .preload = !dcds || !loaded ? 0
                   : all_tiles      ? 2
                                    : 1,
        .preload_depth = !dcds || !(load_z || load_s) ? 0
                         : all_tiles                  ? 2
                                                      : 1,
        .depth = job->has_zs ? &zs : NULL,
        .samples4 = job->msaa,
        .provoking_last = job->provoking_last,
        .targets = t,
        .target_count = targets ? targets : 1};
    const uint32_t tag = g77_framebuffer(
        take(&job->rcl, (G77_FRAMEBUFFER_WORDS + G77_DEPTH_TARGET_WORDS + MF_MAX_RTS * G77_TARGET_WORDS) * 4,
             64, &fbd),
        &fb);
    uint32_t *j = take(&job->rcl, G77_JOB_WORDS * 4, G77_JOB_ALIGN, &va);
    g77_job_header(j, G77_JOB_FRAGMENT, 1, 0, 0, 0, 0);
    g77_fragment(j, fb.x0, fb.y0, fb.x1, fb.y1, fbd | tag);
    if (job->failed) return false;
    submit->rcl_start = va;
    submit->rcl_end = va + G77_JOB_WORDS * 4;

    /* the draws' chain: indices, the order of binning, and this job's tiler context */
    const uint32_t size = G77_MALLOC_VERTEX_WORDS * 4;
    for (uint32_t i = 0; i < draws; i++) {
        uint32_t *w = (uint32_t *)(job->bcl.base + i * size);
        memset(w, 0, 32);
        g77_job_header(w, G77_JOB_MALLOC_VERTEX, i + 1, 0, i, 0,
                       i + 1 < draws ? job->bcl_bo->offset + (i + 1) * size : 0);
        w[14] = tiler;
        w[15] = 0;
    }
    submit->bcl_start = draws ? job->bcl_bo->offset : 0;
    submit->bcl_end = submit->bcl_start + draws * size;
    submit->qma = heap_at(job->tile_alloc);
    submit->qms = heap_given(job);
    if (job->pool) { /* for the next job that takes it: heap_look(), heap_shrink() */
        job->pool->heap_count = draws ? job->heap_count : 0;
        job->pool->heap_draws = draws;
        job->pool->heap_words = draws ? heap - job->rcl_bo->offset : 0;
        if (job->heap_used > job->pool->heap_need) job->pool->heap_need = job->heap_used;
    }

    /* This memory belongs to the job alone. What the hardware writes in it (a job's status, the tiler's state) nobody reads. */
    job->bcl_bo->used = draws ? draws * size : 64;
    job->indirect_bo->used = offset(&job->indirect) ? offset(&job->indirect) : 64;
    job->rcl_bo->used = offset(&job->rcl);
    const bool marks =
        job->dev->ops->submit_cl == mf_iokit_ops.submit_cl && mf_iokit_takes_clean(job->dev->backend);
    uint64_t synced = 0, skipped = 0;
    for (uint32_t i = 0; i < job->bo_count; i++) {
        const struct mf_bo *b = job->bos[i];
        const uint64_t bytes = b->size != ~0u ? b->size : 0;
        const bool mapped = b->map || b->client_mapped;
        submit->bo_handles[i] = b->handle;
        submit->bo_bytes[i] = (uint32_t)bytes;
        const bool filled = b->used && b->map;
        submit->bo_filled[i] = filled ? b->map : NULL;
        submit->bo_used[i] = filled ? b->used : 0;
        if (b->no_sync) {
            mf_bo_mark(submit->bo_nosync_mask, i);
            /* Only here, where it changes no maintenance: the driver uses it to see who draws into a picture on the panel. */
            if (!is_target(job, b)) mf_bo_mark(submit->bo_reads_mask, i);
            if (mapped) skipped += bytes;
            if (mapped && !marks && !b->used && b->size >= 65536u && b->size != ~0u)
                submit->prefer_userspace_sync = true;
        } else if (mapped) {
            synced += bytes;
        }
    }
    submit->bo_handle_count = job->bo_count;
    if (synced || skipped) mf_perf_record_sync(0, synced, skipped, 0, 0);
    job->perf_sync_bytes = synced;
    job->perf_skip_bytes = skipped;
    job->perf_st_emit = ((fb.x1 + 16) / 16 - fb.x0 / 16) * ((fb.y1 + 16) / 16 - fb.y0 / 16);
    job->perf_st_grid = job->draw_tiles_x * job->draw_tiles_y;
    return true;
}
