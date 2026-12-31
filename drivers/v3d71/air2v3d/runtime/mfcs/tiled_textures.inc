// SPDX-License-Identifier: MIT
/* Textures in tiles, on Mali (mfv9_tiled.c). Part of mfcs.c, which is compiled as a whole.
 *
 * A texture's own memory always has its pixels in rows: uploads, read-backs, kernels, views and render targets know nothing else.
 * Once several passes have sampled the same contents, the GPU makes a copy in tiles, and the texture unit reads that one until the
 * contents change. What isn't sampled by the texture unit, changes often, or belongs to others too (IOSurfaces, textures in a
 * buffer) has no copy. If anything goes wrong on the way to one, the draw samples the rows, as it does without all this.
 * All with g_lock held. */
#ifdef MALUM_G77_METAL
#include "mfv9_tiled.h"

enum {
    TILED_BUCKETS = 1024,
    TILED_TEXTURES = 8192, /* so many are kept in mind */
    TILED_AFTER =
        8, /* passes that sampled the same contents. A copy costs about as much as sampling every pixel once */
    TILED_BACK_OFF = 256,   /* passes, after there was no room or no memory for one */
    TILED_IDLE = 256,       /* passes without a use, after which another texture may have the room */
    TILED_SMALLEST = 16384, /* bytes: less than that stays in the GPU's caches anyway */
};
/* A copy is new memory, which the kernel has to find and clear, and a job. When a level begins, all of its textures are due within a few
 * pictures, so they get their copies one after the other: TILED_BURST at once, then TILED_RATE. None while memory is short. */
#define TILED_MAX_BYTES (96u << 20)
#define TILED_BURST (4u << 20)
#define TILED_RATE (64u << 20)              /* bytes a second */
#define TILED_FREE_BYTES (256u << 20)       /* so much has to stay free in the whole system */
#define TILED_SHORT_NS (10 * 1000000000ull) /* after the kernel refused a buffer */

struct tiled_copy {
    struct mf_surface surf;
    uint32_t users;   /* passes, and the texture's entry */
    uint64_t receipt; /* of the job that fills it, until a pass that comes after it is done */
    bool failed;      /* that job has: what is in here isn't the texture */
    uint32_t planes[];
};
struct tiled_texture {
    struct tiled_texture *next;
    uint32_t handle, offset, width, height, pitch, levels;
    enum mf_format format;
    bool cube;
    uint64_t gen;  /* the contents that these are about */
    uint64_t pass; /* the last one that sampled them */
    int32_t uses;  /* passes that did; below 0: after a failure */
    struct tiled_copy *copy;
};
static void *rp_alloc(struct mfrp_pass *ps, uint32_t size, struct mf_bo **bo, uint32_t *offset);
static struct tiled_texture *g_tiled[TILED_BUCKETS];
static uint32_t g_tiled_count;
static uint64_t g_tiled_pass;
static int g_tiled_mode;
static struct mfrp_tiled_stats g_tiled_stats;
static uint64_t g_tiled_next;  /* no copy before that time */
static uint64_t g_tiled_short; /* memory is short until then */

/* The system's free memory, looked at ten times a second. Where that isn't allowed, only the kernel's refusals count. */
static bool tiled_memory(uint64_t now, uint32_t bytes) {
    static uint64_t looked, free_bytes = ~0ull;
    if (now < g_tiled_short) return false;
    if (!looked || now - looked > 100000000u) {
        uint64_t pages = 0, size = 0;
        size_t n = sizeof(pages), m = sizeof(size);
        looked = now;
        free_bytes = !sysctlbyname("vm.page_free_count", &pages, &n, NULL, 0) &&
                             !sysctlbyname("vm.pagesize", &size, &m, NULL, 0)
                         ? pages * size
                         : ~0ull;
    }
    return free_bytes >= (uint64_t)TILED_FREE_BYTES + bytes;
}

static struct tiled_texture **tiled_bucket(uint32_t handle) {
    return &g_tiled[(handle * 0x9e3779b1u >> 16) % TILED_BUCKETS];
}
static void tiled_release(struct tiled_copy *c) {
    if (!c || --c->users) return;
    g_tiled_stats.bytes -= c->surf.bo->size;
    g_tiled_stats.copies--;
    rp_bo_give_locked(c->surf.bo);
    free(c);
}
static void tiled_drop(struct tiled_texture *t) {
    tiled_release(t->copy);
    t->copy = NULL;
}

/* The texture's memory is written to, or goes away. */
static void rp_tiled_forget_locked(uint32_t handle) {
    for (struct tiled_texture **at = tiled_bucket(handle), *t; (t = *at);) {
        if (t->handle != handle) {
            at = &t->next;
            continue;
        }
        *at = t->next;
        tiled_drop(t);
        free(t);
        g_tiled_count--;
    }
}
static void rp_tiled_short_locked(void) {
    g_tiled_short = mf_perf_now_ns() + TILED_SHORT_NS;
}
/* What no pass uses: all of it, or what nobody has sampled for a while. */
static bool rp_tiled_purge_locked(bool all) {
    const uint32_t before = g_tiled_count;
    for (uint32_t i = 0; i < TILED_BUCKETS; i++)
        for (struct tiled_texture **at = &g_tiled[i], *t; (t = *at);) {
            if (!all && t->pass + TILED_IDLE > g_tiled_pass) {
                at = &t->next;
                continue;
            }
            *at = t->next;
            tiled_drop(t);
            free(t);
            g_tiled_count--;
        }
    return g_tiled_count != before;
}

/* The pass is over, or another one goes on with its job. */
static void rp_tiled_release_locked(struct mfrp_pass *ps) {
    for (uint32_t i = 0; i < ps->ntiled; i++)
        tiled_release(ps->tiled[i]);
    free(ps->tiled);
    ps->tiled = NULL;
    ps->ntiled = ps->cap_tiled = 0;
    ps->tiled_pass = 0;
}
/* The job of 'ps' is done. False: one that filled a copy it sampled is not, so the picture is wrong. The kernel does not say so by itself:
 * the pass's own job ended well. The next draw that samples the texture takes its rows again (rp_tiled). */
static bool rp_tiled_filled_locked(struct mfrp_pass *ps) {
    bool ok = true;
    for (uint32_t i = 0; i < ps->ntiled; i++) {
        struct tiled_copy *c = ps->tiled[i];
        if (c->receipt && !mf_iokit_wait_seqno(g_kio_used, c->receipt)) c->failed = true;
        c->receipt = 0;
        ok &= !c->failed;
    }
    return ok;
}
static void rp_tiled_hand_over_locked(struct mfrp_pass *ps, struct mfrp_pass *to) {
    to->tiled = ps->tiled, to->ntiled = ps->ntiled, to->cap_tiled = ps->cap_tiled;
    ps->tiled = NULL, ps->ntiled = ps->cap_tiled = 0;
    ps->tiled_pass = 0;
}

static struct tiled_copy *tiled_make(struct mfrp_pass *ps, const struct tiled_texture *t,
                                     const struct mfcs_texture *bt, struct mf_bo *rows, bool *later) {
    struct mf_surface to = {
        .format = t->format, .width = t->width, .height = t->height, .levels = t->levels, .cube = t->cube};
    to.tiling = mfv9_tiled_kind(t->format, t->width, t->height, (g_tiled_mode & MFRP_TILED_AFBC) != 0);
    if (to.tiling == MF_TILING_RASTER) return NULL;
    const uint32_t bytes = mfv9_tiled_layout(&to);
    if (!bytes || bytes > TILED_MAX_BYTES / 2) return NULL;
    const uint64_t now = mf_perf_now_ns();
    if (now < g_tiled_next || !tiled_memory(now, bytes)) {
        *later = true;
        return NULL;
    }
    if (g_tiled_stats.bytes + bytes > TILED_MAX_BYTES &&
        (!rp_tiled_purge_locked(false) || g_tiled_stats.bytes + bytes > TILED_MAX_BYTES))
        return NULL;
    MF_STALL(MF_STALL_TILES, bytes);
    /* 't' was sampled just now, so it is still there. Below, a new buffer may cost it (rp_reclaim_locked): it is not used again. */
    const uint32_t levels = t->levels, count = levels * (t->cube ? 6 : 1);
    struct mf_surface from = {.bo = rows,
                              .offset = bt->offset,
                              .width = t->width,
                              .height = t->height,
                              .stride = bt->pitch,
                              .format = t->format,
                              .levels = t->levels,
                              .cube = t->cube,
                              .level_at = bt->level_offset,
                              .level_stride = bt->level_pitch};
    for (uint32_t l = 0; l < levels; l++)
        if (((l ? bt->level_pitch[l] : bt->pitch) | (rows->offset + (l ? bt->level_offset[l] : bt->offset))) &
            63)
            return NULL;
    struct tiled_copy *c = calloc(1, sizeof(*c) + count * 32);
    if (!c) return NULL;
    c->surf = to;
    c->users = 1;
    struct mf_bo *mem;
    uint32_t at;
    if (!(c->surf.bo = rp_bo_take_locked(bytes, false, "tiled texture"))) {
        free(c);
        return NULL;
    }
    g_tiled_stats.bytes += c->surf.bo->size;
    g_tiled_stats.copies++;
    c->surf.planes = c->planes;
    c->surf.plane_levels = levels;
    mfv9_tiled_planes(&c->surf, c->planes);
    struct mf_submit_cl job;
    bool post = false;
    uint64_t receipt = 0;
    if (rp_alloc(ps, mfv9_tiled_job_bytes(&c->surf), &mem, &at) &&
        mfv9_tiled_job(&g_dev, &from, &c->surf, mem, at, &job))
        receipt = mf_iokit_submit_cl_async(g_kio_used, &job, &post);
    if (!receipt) {
        tiled_release(c);
        return NULL;
    }
    c->receipt = receipt;
    ps->copy_receipt = receipt; /* until the pass's own job is behind it in the queue */
    const uint64_t least = now - TILED_BURST * 1000000000ull / TILED_RATE;
    if (g_tiled_next < least) g_tiled_next = least;
    g_tiled_next += bytes * 1000000000ull / TILED_RATE;
    g_tiled_stats.made++;
    g_tiled_stats.made_bytes += bytes;
    return c;
}

static struct tiled_texture *tiled_find(const struct mfcs_texture *bt, const struct mf_surface *s,
                                        uint32_t levels) {
    struct tiled_texture *t = *tiled_bucket(bt->handle);
    while (t && (t->handle != bt->handle || t->offset != bt->offset || t->format != s->format ||
                 t->width != bt->width || t->height != bt->height || t->pitch != bt->pitch ||
                 t->levels != levels || t->cube != s->cube))
        t = t->next;
    return t;
}

static bool tiled_room(struct mfrp_pass *ps) {
    if (ps->ntiled < ps->cap_tiled) return true;
    const uint32_t cap = ps->cap_tiled ? 2 * ps->cap_tiled : 32;
    struct tiled_copy **more = realloc(ps->tiled, cap * sizeof(*more));
    if (!more) return false;
    ps->tiled = more, ps->cap_tiled = cap;
    return true;
}

/* The draw samples 'bt' through the texture unit. If there is a copy, or it is time to make one, '*s' (its rows) becomes that. */
static bool rp_tiled(struct mfrp_pass *ps, const struct mfcs_texture *bt, struct mf_surface *s) {
    if (!g_tiled_mode || !bt->gen || !bt->owned_bo || bt->surface_id || bt->alias || !rp_ordered())
        return false;
    if ((bt->kind != MFCS_TEX_2D && bt->kind != MFCS_TEX_CUBE) ||
        bt->layers > (bt->kind == MFCS_TEX_CUBE ? 6u : 1u))
        return false;
    const uint32_t levels = bt->levels > 1 ? bt->levels : 1;
    if ((uint64_t)bt->pitch * bt->height < TILED_SMALLEST || levels > MFCS_MAX_LEVELS) return false;
    struct tiled_texture *t = tiled_find(bt, s, levels);
    if (!t) {
        if (g_tiled_count >= TILED_TEXTURES && !rp_tiled_purge_locked(false)) return false;
        if (!(t = calloc(1, sizeof(*t)))) return false;
        struct tiled_texture **bucket = tiled_bucket(bt->handle);
        *t = (struct tiled_texture){.next = *bucket,
                                    .handle = bt->handle,
                                    .offset = bt->offset,
                                    .width = bt->width,
                                    .height = bt->height,
                                    .pitch = bt->pitch,
                                    .levels = levels,
                                    .format = s->format,
                                    .cube = s->cube,
                                    .gen = bt->gen};
        *bucket = t;
        g_tiled_count++;
    }
    if (t->gen != bt->gen) {
        tiled_drop(t);
        t->gen = bt->gen, t->uses = 0, t->pass = 0;
    }
    if (t->copy && t->copy->failed) {
        tiled_drop(t);
        t->uses = -TILED_BACK_OFF;
    }
    if (!ps->tiled_pass) ps->tiled_pass = ++g_tiled_pass;
    if (t->pass != ps->tiled_pass) { /* the first draw of this pass that samples it */
        if (!tiled_room(ps)) return false;
        t->pass = ps->tiled_pass;
        /* A pass that is kept back, or in the compositor's open job, may still have to write the texture. */
        const bool now = !t->copy && ++t->uses >= TILED_AFTER && !kept_count && !held_count && !g_fold.fold;
        bool later = false;
        struct tiled_copy *c = now ? tiled_make(ps, t, bt, s->bo, &later) : t->copy;
        if (c) {
            ps->tiled[ps->ntiled++] = c;
            c->users++;
        }
        if (now) {
            if (!(t = tiled_find(bt, s, levels))) {
                tiled_release(c);
                return false;
            }
            t->copy = c;
            if (!c && !later) t->uses = -TILED_BACK_OFF;
        }
    }
    if (!t->copy) return false;
    const uint32_t wanted = s->levels;
    *s = t->copy->surf;
    s->levels = wanted;
    g_tiled_stats.used++;
    return true;
}

void mfrp_set_tiled(int mode) {
    if (__atomic_load_n(&g_tiled_mode, __ATOMIC_RELAXED) == mode) return;
    rp_lock();
    __atomic_store_n(&g_tiled_mode, mode, __ATOMIC_RELAXED);
    rp_tiled_purge_locked(true); /* those of passes that still run go with them */
    pthread_mutex_unlock(&g_lock);
}
void mfrp_tiled_stats(struct mfrp_tiled_stats *out) {
    rp_lock();
    *out = g_tiled_stats;
    pthread_mutex_unlock(&g_lock);
}
#else
void mfrp_set_tiled(int mode) {
    (void)mode;
}
void mfrp_tiled_stats(struct mfrp_tiled_stats *out) {
    *out = (struct mfrp_tiled_stats){0};
}
#endif
