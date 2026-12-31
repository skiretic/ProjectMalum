/* SPDX-License-Identifier: MIT */
/* Descriptors of Mali Valhall v9 (Mali-G77), as the job manager and the shader cores read them.
 * Freestanding C, usable from a kext. Bit positions are hardware facts; desc_test.c checks every function
 * against the packers that Mesa generates from its v9 description.
 * All of them are from that description: src/panfrost/genxml/v9.xml (MIT). The functions are written for this driver. */
#ifndef G77_DESC_H
#define G77_DESC_H
#include <stdint.h>
#if __STDC_HOSTED__
#include <string.h>
#endif

typedef uint32_t g77_u32;
typedef uint64_t g77_u64;

static inline void g77_bits(g77_u32 *w, unsigned word, unsigned bit, unsigned size, g77_u64 v) {
    const g77_u32 mask = size == 32 ? ~0u : (1u << size) - 1;
    w[word] |= ((g77_u32)v & mask) << bit;
}
static inline void g77_addr(g77_u32 *w, unsigned word, g77_u64 a) {
    w[word] |= (g77_u32)a;
    w[word + 1] |= (g77_u32)(a >> 32);
}
static inline void g77_float(g77_u32 *w, unsigned word, float f) {
    __builtin_memcpy(&w[word], &f, 4);
}
static inline unsigned g77_log2(unsigned v) { /* rounds up */
    unsigned n = 0;
    while ((1u << n) < v)
        n++;
    return n;
}

/* ---- jobs: 128-byte aligned; header 32 bytes ------------------------------------------------------- */
enum {
    G77_JOB_NULL = 1,
    G77_JOB_WRITE_VALUE = 2,
    G77_JOB_CACHE_FLUSH = 3,
    G77_JOB_COMPUTE = 4,
    G77_JOB_FRAGMENT = 9,
    G77_JOB_MALLOC_VERTEX = 11
};
enum {
    G77_WRITE_CYCLES = 1,
    G77_WRITE_TIMESTAMP = 2,
    G77_WRITE_ZERO = 3,
    G77_WRITE_U32 = 6,
    G77_WRITE_U64 = 7
};
enum { G77_JOB_ALIGN = 128, G77_JOB_WORDS = 32, G77_MALLOC_VERTEX_WORDS = 96 };

/* index 1..65535, unique in a chain; deps are indices of earlier jobs of the same chain, 0 = none */
static inline void g77_job_header(g77_u32 *job, unsigned type, unsigned index, unsigned dep1, unsigned dep2,
                                  int barrier, g77_u64 next) {
    g77_bits(job, 4, 1, 7, type);
    g77_bits(job, 4, 8, 1, barrier != 0);
    g77_bits(job, 4, 16, 16, index);
    g77_bits(job, 5, 0, 16, dep1);
    g77_bits(job, 5, 16, 16, dep2);
    g77_addr(job, 6, next);
}
static inline g77_u32 g77_job_status(const volatile g77_u32 *job) {
    return job[0];
} /* 1 = done */
static inline g77_u64 g77_job_fault_pointer(const volatile g77_u32 *job) {
    return job[2] | (g77_u64)job[3] << 32;
}

static inline void g77_write_value(g77_u32 *job, unsigned type, g77_u64 address, g77_u64 value) {
    g77_addr(job, 8, address);
    g77_bits(job, 10, 0, 32, type);
    g77_addr(job, 12, value);
}

/* clean and invalidate the shader cores' caches, not the L2 */
static inline void g77_cache_flush(g77_u32 *job, int l2) {
    g77_bits(job, 8, 0, 3, 7);
    g77_bits(job, 8, 16, 2, 3);
    g77_bits(job, 8, 24, 2, 3);
    g77_bits(job, 9, 0, 2, l2 ? 3 : 0);
}

struct g77_shader_env {
    g77_u64 resources; /* table of resource tables; low bits = number of tables */
    g77_u64 shader, thread_storage, fau;
    unsigned fau_count; /* 64-bit entries */
    unsigned attribute_offset;
};
static inline void g77_shader_env(g77_u32 *w, const struct g77_shader_env *e) {
    g77_bits(w, 0, 0, 32, e->attribute_offset);
    g77_bits(w, 1, 0, 8, e->fau_count);
    g77_addr(w, 8, e->resources);
    g77_addr(w, 10, e->shader);
    g77_addr(w, 12, e->thread_storage);
    g77_addr(w, 14, e->fau);
}

static inline void g77_compute(g77_u32 *job, const unsigned size[3], const unsigned count[3], int merge,
                               const struct g77_shader_env *env) {
    for (unsigned i = 0; i < 3; i++) {
        g77_bits(job, 8, 10 * i, 10, size[i] - 1);
        g77_bits(job, 10 + i, 0, 32, count[i]);
    }
    g77_bits(job, 8, 31, 1, merge != 0);
    g77_bits(job, 9, 0, 14, 1); /* task increment */
    g77_bits(job, 9, 14, 2, 2); /* along Z */
    g77_shader_env(job + 16, env);
}

/* tiles are 16x16 pixels, bounds inclusive. fbd carries the tag of g77_framebuffer(). */
static inline void g77_fragment(g77_u32 *job, unsigned x0, unsigned y0, unsigned x1, unsigned y1,
                                g77_u64 fbd) {
    g77_bits(job, 8, 0, 12, x0 / 16);
    g77_bits(job, 8, 16, 12, y0 / 16);
    g77_bits(job, 9, 0, 12, x1 / 16);
    g77_bits(job, 9, 16, 12, y1 / 16);
    g77_addr(job, 10, fbd);
}

/* Only the tiles whose bit is set: one bit per 32x32 pixels of the framebuffer, rows of 'stride' bytes, a
 * multiple of 8; 64-byte aligned. */
static inline void g77_fragment_tiles(g77_u32 *job, g77_u64 map, unsigned stride) {
    g77_bits(job, 9, 31, 1, 1);
    g77_addr(job, 12, map);
    g77_bits(job, 14, 0, 8, stride);
}

/* ---- framebuffer: 64-byte aligned, 32 words + 16 per target ---------------------------------------- */
enum {
    G77_FRAMEBUFFER_WORDS = 32,
    G77_DEPTH_TARGET_WORDS = 16,
    G77_TARGET_WORDS = 16,
    G77_TILE_BYTES = 4096
};
enum {
    G77_INTERNAL_RGBA8 = 1,
    G77_INTERNAL_RGB10A2 = 2,
    G77_INTERNAL_R16F = 16,
    G77_INTERNAL_RG16F = 17,
    G77_INTERNAL_RGBA16F = 18,
    G77_INTERNAL_RG11B10F = 20,
    G77_INTERNAL_RAW8 = 32,
    G77_INTERNAL_RAW32 = 34
};
/* with a float internal format the numbers from 16 on mean the float formats: 19 is RGBA16F */
enum {
    G77_COLOR_RAW8 = 0,
    G77_COLOR_RAW32 = 3,
    G77_COLOR_RGBA8 = 19,
    G77_COLOR_RGBA16F = 19,
    G77_COLOR_RGB10A2 = 24
};
enum { G77_SWIZZLE_RGBA = 0 | 1 << 3 | 2 << 6 | 3 << 9, G77_SWIZZLE_BGRA = 2 | 1 << 3 | 0 << 6 | 3 << 9 };

/* how pixels lie in memory */
enum {
    G77_LINEAR = 0,
    G77_TILES = 1, /* 16x16 pixels in a tile, tiles in rows: 'row stride' is that of a row of tiles */
    G77_AFBC =
        2 /* compressed blocks of 16x16 pixels: 16 bytes of header for each, and their contents behind */
};
/* AFBC compression modes (Mesa's v9.xml) */
enum { G77_AFBC_R8 = 0, G77_AFBC_RG8 = 3, G77_AFBC_RGBA8 = 10, G77_AFBC_RGB10A2 = 11 };
struct g77_afbc {
    unsigned mode, body; /* body: from the headers to the contents */
    int ytr;             /* red, green and blue are kept as brightness and differences, without loss */
};

struct g77_target {
    g77_u64 base;        /* 64-byte aligned; AFBC: 128 */
    unsigned row_stride; /* 64-byte aligned; AFBC: of the headers, 16-byte aligned */
    unsigned layout;     /* G77_LINEAR, or for one sample per pixel one of the others */
    struct g77_afbc afbc;
    unsigned internal, writeback, swizzle, srgb;
    unsigned tile_bytes_per_pixel; /* of the internal format */
    int clear;
    int discard;   /* only in the tile buffer: not written */
    int all_tiles; /* tiles without a primitive are written too, as with a clear: they hold what was loaded */
    unsigned
        surface_stride; /* 4 samples: each is a picture of its own, this far from the one before; 0: their average is written */
    int first_sample;       /* or only the first: the last draw has put the average there */
    g77_u32 clear_color[4]; /* in the internal format */
};
/* Depth as 32-bit float and stencil as 8 bits, each in linear memory of its own, 64-byte aligned. 0: only in the tile buffer. */
struct g77_depth_target {
    g77_u64 depth, stencil;
    unsigned depth_stride, stencil_stride;
    unsigned depth_surface, stencil_surface; /* 4 samples: from one to the next */
    float clear_depth;
    unsigned clear_stencil;
    int depth16;
    int clean_depth, clean_stencil; /* tiles without a primitive are written too: they hold the clear value */
};
struct g77_framebuffer {
    unsigned width, height;
    unsigned x0, y0, x1, y1; /* pixels that are written, inclusive */
    g77_u64 sample_table;    /* g77_sample_table() */
    g77_u64 tiler;           /* 0: nothing was binned */
    g77_u64 pre_frame_dcds;  /* 3 draws, 0: none. The first loads the old contents. */
    int preload;             /* the first draw loads the colours, and */
    int average;       /* the third runs when a tile is done, with the same numbers: averages of samples */
    int preload_depth; /* the second depth and stencil. 1: where primitives touch the tile, 2: in every tile */
    const struct g77_depth_target *depth; /* or NULL */
    const struct g77_target *targets;     /* 1..8: a pass without colours has one that is not stored */
    unsigned target_count;
    int samples4; /* 4 samples per pixel, else one */
    int provoking_last; /* as g77_tiler() has it */
};
/* 64 words, 64-byte aligned: one sample, in the middle of the pixel; or 4, where Metal has them, in 1/256 */
static inline void g77_sample_table(g77_u32 *w, int samples4) {
    w[0] = w[32] = 128 | 128 << 16;
    if (samples4) w[0] = 96 | 32 << 16, w[1] = 224 | 96 << 16, w[2] = 32 | 160 << 16, w[3] = 160 | 224 << 16;
}
enum { G77_SAMPLES_1 = 0, G77_SAMPLES_ROTATED_4 = 2 }; /* patterns */
enum {
    G77_WRITE_ONE = 0,
    G77_WRITE_AVERAGE = 1,
    G77_WRITE_EACH = 3
}; /* what a target's memory gets of the samples */

/* w: 32 + 16 per target words, and 16 if depth or stencil has memory; zeroed. Returns the bits to add to the address. */
static inline g77_u32 g77_framebuffer(g77_u32 *w, const struct g77_framebuffer *f) {
    unsigned bytes = 0;
    for (unsigned i = 0; i < f->target_count; i++)
        bytes += f->targets[i].tile_bytes_per_pixel * (f->samples4 ? 4 : 1);
    unsigned tile = G77_TILE_BYTES / bytes;
    while (tile & (tile - 1))
        tile &= tile - 1;
    if (tile > 256) tile = 256;
    g77_bits(w, 0, 0, 3, f->preload ? 3 - f->preload : 0);
    g77_bits(w, 0, 3, 3, f->preload_depth ? 3 - f->preload_depth : 0);
    g77_bits(w, 0, 6, 3, f->average ? 3 - f->average : 0);
    g77_addr(w, 4, f->sample_table);
    g77_addr(w, 6, f->pre_frame_dcds);
    g77_bits(w, 8, 0, 16, f->width - 1);
    g77_bits(w, 8, 16, 16, f->height - 1);
    g77_bits(w, 9, 0, 16, f->x0);
    g77_bits(w, 9, 16, 16, f->y0);
    g77_bits(w, 10, 0, 16, f->x1);
    g77_bits(w, 10, 16, 16, f->y1);
    if (f->samples4) g77_bits(w, 11, 0, 3, 2), g77_bits(w, 11, 3, 3, G77_SAMPLES_ROTATED_4);
    g77_bits(w, 11, 6, 3, 2); /* tie break */
    g77_bits(w, 11, 9, 4, g77_log2(tile));
    g77_bits(w, 11, 14, 1, !f->provoking_last); /* first vertex provokes, as for the tiler */
    g77_bits(w, 11, 19, 4, f->target_count - 1);
    g77_bits(w, 11, 24, 8, (tile * bytes + 1023) >> 10);
    g77_bits(w, 12, 16, 2,
             f->depth ? 2 : 1); /* depth in the tile buffer: 32-bit float, or 24 bits that nobody uses */
    unsigned at = G77_FRAMEBUFFER_WORDS;
    if (f->depth) {
        const struct g77_depth_target *d = f->depth;
        g77_bits(w, 12, 0, 8, d->clear_stencil);
        g77_bits(w, 12, 8, 1, d->stencil != 0);
        g77_bits(w, 12, 18, 1, d->depth != 0);
        g77_float(w, 13, d->clear_depth);
        if (d->depth || d->stencil) {
            g77_u32 *t = w + at;
            at += G77_DEPTH_TARGET_WORDS;
            g77_bits(w, 12, 21, 1, 1);
            if (d->depth) {
                g77_bits(t, 0, 0, 4, d->depth16 ? 1 : 14); /* 16 bits, or 32-bit float */
                g77_bits(t, 0, 4, 4, 2);                   /* linear */
                g77_addr(t, 8, d->depth);
                g77_bits(t, 10, 0, 32, d->depth_stride);
                if (f->samples4)
                    g77_bits(t, 0, 8, 2, G77_WRITE_EACH), g77_bits(t, 11, 0, 32, d->depth_surface);
            }
            if (d->stencil) {
                g77_bits(t, 0, 16, 4, 1); /* 8 bits */
                g77_bits(t, 0, 20, 4, 2);
                g77_addr(t, 12, d->stencil);
                g77_bits(t, 14, 0, 32, d->stencil_stride);
                if (f->samples4)
                    g77_bits(t, 0, 24, 2, G77_WRITE_EACH), g77_bits(t, 15, 0, 32, d->stencil_surface);
            }
            g77_bits(t, 0, 31, 1, (d->depth && d->clean_depth) || (d->stencil && d->clean_stencil));
        }
    }
    g77_addr(w, 14, f->tiler);

    unsigned offset = 0;
    for (unsigned n = 0; n < f->target_count; n++) {
        const struct g77_target *c = &f->targets[n];
        g77_u32 *t = w + at + n * G77_TARGET_WORDS;
        g77_bits(t, 0, 4, 12, offset >> 4);
        g77_bits(t, 0, 26, 6, c->internal);
        g77_bits(t, 1, 0, 1, !c->discard);
        g77_bits(t, 1, 3, 5, c->writeback);
        g77_bits(t, 1, 8, 4, c->layout == G77_TILES ? 1 : c->layout == G77_AFBC ? 12 : 2);
        if (c->layout == G77_AFBC) {
            g77_bits(t, 2, 0, 1, c->afbc.ytr != 0);
            g77_bits(t, 2, 10, 6, c->afbc.mode);
        }
        if (f->samples4)
            g77_bits(t, 1, 12, 2,
                     c->surface_stride ? G77_WRITE_EACH
                     : c->first_sample ? G77_WRITE_ONE
                                       : G77_WRITE_AVERAGE);
        g77_bits(t, 1, 14, 1, c->srgb);
        g77_bits(t, 1, 16, 12, c->swizzle);
        g77_bits(t, 1, 31, 1,
                 (c->clear || c->all_tiles) && !c->discard); /* tiles without a primitive are written too */
        g77_addr(t, 8, c->base);
        g77_bits(t, 10, 0, 32, c->row_stride);
        g77_bits(t, 11, 0, 32, c->layout == G77_AFBC ? c->afbc.body : c->surface_stride);
        if (c->clear)
            for (unsigned i = 0; i < 4; i++)
                t[12 + i] = c->clear_color[i];
        offset += tile * c->tile_bytes_per_pixel * (f->samples4 ? 4 : 1);
    }
    return 1 | (at != G77_FRAMEBUFFER_WORDS) << 1 |
           (f->target_count - 1) << 2; /* a framebuffer, depth target, targets */
}

/* ---- tiler ------------------------------------------------------------------------------------------ */
enum { G77_HEAP_WORDS = 8, G77_TILER_WORDS = 48 };
static inline void g77_tiler_heap(g77_u32 *w, g77_u64 base, g77_u32 size) { /* 2 MiB chunks */
    g77_bits(w, 0, 0, 4, 9);
    g77_bits(w, 0, 4, 4, 2);
    g77_bits(w, 0, 8, 2, 3);
    g77_bits(w, 1, 0, 32, size);
    g77_addr(w, 2, base);
    g77_addr(w, 4, base);
    g77_addr(w, 6, base + size);
}
static inline void g77_tiler(g77_u32 *w, unsigned width, unsigned height, unsigned hierarchy, g77_u64 heap,
                             int samples4, int provoking_last) {
    g77_bits(w, 2, 0, 13, hierarchy);
    if (samples4) g77_bits(w, 2, 13, 3, G77_SAMPLES_ROTATED_4);
    g77_bits(w, 2, 18, 1, !provoking_last); /* first vertex provokes */
    g77_bits(w, 3, 0, 16, width - 1);
    g77_bits(w, 3, 16, 16, height - 1);
    g77_addr(w, 6, heap);
}

/* ---- resources -------------------------------------------------------------------------------------- */
enum { G77_STAGE_COMPUTE = 1, G77_STAGE_FRAGMENT = 2, G77_STAGE_VERTEX = 3 };
struct g77_program {
    g77_u64 binary;
    unsigned stage, registers; /* registers: up to 32 or 64 */
    unsigned preload;          /* bit n: register 48 + n */
    int helper_threads;        /* fragment: derivatives */
    int full_warps;            /* the varying shader; position shaders run in half warps */
};
static inline void g77_program(g77_u32 *w, const struct g77_program *p) {
    g77_bits(w, 0, 0, 4, 8);
    g77_bits(w, 0, 4, 4, p->stage);
    if (p->stage == G77_STAGE_FRAGMENT) g77_bits(w, 0, 8, 1, 1); /* coverage bitmask: GL */
    if (p->stage == G77_STAGE_VERTEX) g77_bits(w, 0, 8, 2, !p->full_warps);
    g77_bits(w, 0, 28, 1, p->helper_threads != 0);
    g77_bits(w, 0, 30, 2, p->registers <= 32 ? 2 : 0);
    g77_bits(w, 1, 0, 16, p->preload);
    g77_addr(w, 2, p->binary);
}
static inline void g77_no_local_storage(g77_u32 *w) {
    g77_bits(w, 1, 0, 5, 31);
} /* no workgroup memory */
/* 'bytes' for each thread, a power of two from 16 on; the memory, page aligned, holds that for every thread of every core.
 * Packed addressing, as Mesa does it: the compiler's code has no fix-up for flat addresses. */
static inline void g77_stack(g77_u32 *w, unsigned bytes, g77_u64 memory) {
    g77_bits(w, 0, 0, 5, g77_log2(bytes) - 4);
    g77_addr(w, 2, memory >> 8);
    g77_bits(w, 3, 28, 4, 1); /* packed */
}
/* 'bytes' for each workgroup, a power of two from 128 on; 'instances', a power of two: workgroups that a core runs at
 * once. The memory holds bytes * instances * (highest core number + 1), page aligned. */
static inline void g77_workgroup_memory(g77_u32 *w, unsigned bytes, unsigned instances, g77_u64 memory) {
    g77_bits(w, 1, 0, 5, g77_log2(instances));
    g77_bits(w, 1, 8, 5, g77_log2(bytes) + 1);
    g77_addr(w, 4, memory);
}
static inline void g77_resource(g77_u32 *w, g77_u64 table, g77_u32 bytes) {
    g77_addr(w, 0, table);
    g77_bits(w, 1, 24, 1, 1);
    g77_addr(w, 2, bytes);
}
static inline void g77_buffer(g77_u32 *w, g77_u64 address, g77_u32 bytes) {
    g77_bits(w, 0, 0, 4, 9);
    g77_bits(w, 0, 4, 4, 1);
    g77_bits(w, 1, 0, 32, bytes);
    g77_addr(w, 2, address);
}
/* a vertex attribute in the buffer of resource (table, index), one step per vertex */
static inline void g77_attribute(g77_u32 *w, unsigned format, unsigned offset, unsigned stride,
                                 unsigned table, unsigned index) {
    g77_bits(w, 0, 0, 4, 5);
    g77_bits(w, 0, 4, 4, 1);
    g77_bits(w, 0, 8, 1, 1); /* base vertex counts */
    g77_bits(w, 0, 10, 22, format);
    g77_bits(w, 1, 0, 6, table);
    g77_bits(w, 2, 0, 32, offset);
    g77_bits(w, 3, 0, 32, index);
    g77_bits(w, 4, 0, 32, stride);
}
/* a step after 'divisor' instances, at least one */
static inline void g77_attribute_per_instance(g77_u32 *w, unsigned divisor) {
    w[0] &= ~(1u << 8);
    g77_bits(w, 1, 6, 2, 1);
    if (divisor < 2) return;
    w[0] &= ~0xf0u;
    unsigned r = 0;
    while (divisor >> (r + 1))
        r++;
    g77_bits(w, 1, 24, 5, r);
    if (!(divisor & (divisor - 1))) {
        g77_bits(w, 0, 4, 4, 2); /* a shift */
        return;
    }
    /* a multiplication with 2^(32 + r) / divisor, rounded; its highest bit is not written. Rounded down: one instance is added before */
    const g77_u64 half = ((g77_u64)1 << (32 + r)) + divisor / 2;
    g77_bits(w, 0, 4, 4, 3);
    g77_bits(w, 1, 29, 1, half % divisor > divisor / 2);
    g77_bits(w, 5, 0, 32, (g77_u32)(half / divisor - ((g77_u64)1 << 31)));
}
/* pixel formats: index << 12 | component order */
#define G77_FORMAT_RGBA8 (187u << 12)
#define G77_FORMAT_BGRA8 (187u << 12 | 4)
#define G77_FORMAT_SRGB (1u << 20)
/* formats of the tile buffer, for blending and for LD_TILE. The order of the components in memory is the
 * target's business (swizzle). Raw targets use the format of the memory. */
#define G77_TILE_RGBA8 (237u << 12)
#define G77_TILE_RGB10A2 (238u << 12)
#define G77_TILE_RGBA16F (223u << 12)
#define G77_RAW_R32UI (133u << 12 | 16)
#define G77_RAW_R8UI (131u << 12 | 16)
static inline void g77_texture_2d(g77_u32 *w, unsigned width, unsigned height, unsigned format,
                                  g77_u64 plane) {
    g77_bits(w, 0, 0, 4, 2);
    g77_bits(w, 0, 4, 3, 2);
    g77_bits(w, 0, 10, 22, format);
    g77_bits(w, 1, 0, 16, width - 1);
    g77_bits(w, 1, 16, 16, height - 1);
    g77_bits(w, 2, 0, 12, G77_SWIZZLE_RGBA);
    g77_addr(w, 4, plane);
}
/* Its pixels don't lie in rows one by one: tiles, AFBC, and compressed blocks, these also with their blocks in rows. As Mesa sets it.
 * Without it the MT6893 spreads each BC block over 8x2 pixels. */
static inline void g77_texture_interleaved(g77_u32 *w) {
    g77_bits(w, 2, 12, 1, 1);
}
/* six planes for each level: the levels of +X, those of -X, +Y, -Y, +Z, -Z */
static inline void g77_texture_cube(g77_u32 *w) {
    w[0] &= ~(7u << 4);
}
/* 'n' levels: as many planes at 'plane', the largest first */
static inline void g77_texture_levels(g77_u32 *w, unsigned n) {
    g77_bits(w, 2, 16, 5, n - 1);
    g77_bits(w, 3, 16, 13, (n - 1) << 8);
}
/* 'n' pictures one behind the other: as many planes at 'plane' */
static inline void g77_texture_layers(g77_u32 *w, unsigned n) {
    g77_bits(w, 6, 0, 16, n - 1);
}
/* ASTC with blocks of 8x8 pixels, the rows of blocks one behind the other. 'wide': decoded to 16-bit floats, for all but sRGB. */
static inline void g77_plane_astc8(g77_u32 *w, g77_u64 address, unsigned row_stride, unsigned rows,
                                   int wide) {
    g77_bits(w, 0, 0, 4, 10);
    g77_bits(w, 0, 4, 4, 4);
    g77_bits(w, 0, 8, 4, 2); /* linear */
    g77_bits(w, 0, 25, 1, wide != 0);
    g77_bits(w, 0, 26, 3, 4); /* 8 pixels wide, */
    g77_bits(w, 0, 29, 3, 4); /* and high */
    g77_bits(w, 1, 0, 32, row_stride * rows);
    g77_addr(w, 2, address);
    g77_bits(w, 4, 0, 32, row_stride);
}
static inline void g77_plane_linear(g77_u32 *w, g77_u64 address, unsigned row_stride, unsigned height,
                                    unsigned clump_format) {
    g77_bits(w, 0, 0, 4, 10);
    g77_bits(w, 0, 4, 4, 1); /* generic */
    g77_bits(w, 0, 8, 4, 2); /* linear */
    g77_bits(w, 0, 24, 8, clump_format);
    g77_bits(w, 1, 0, 32, row_stride * height);
    g77_addr(w, 2, address);
    g77_bits(w, 4, 0, 32, row_stride);
}
/* the same pixels in tiles; 'rows': of tiles, 'row_stride' bytes from one to the next */
static inline void g77_plane_tiles(g77_u32 *w, g77_u64 address, unsigned row_stride, unsigned rows,
                                   unsigned clump_format) {
    g77_plane_linear(w, address, row_stride, rows, clump_format);
    w[0] &= ~(15u << 8);
    g77_bits(w, 0, 8, 4, 1);
}
/* AFBC: 'header_bytes' of headers, all in all 'bytes' */
static inline void g77_plane_afbc(g77_u32 *w, g77_u64 address, unsigned row_stride, unsigned header_bytes,
                                  unsigned bytes, const struct g77_afbc *a) {
    g77_bits(w, 0, 0, 4, 10);
    g77_bits(w, 0, 4, 4, 6); /* AFBC, blocks of 16x16 (0) */
    g77_bits(w, 0, 16, 1, a->ytr != 0);
    g77_bits(w, 0, 20, 1, 1); /* prefetch, as Mesa does */
    g77_bits(w, 0, 26, 6, a->mode);
    g77_bits(w, 1, 0, 32, bytes);
    g77_addr(w, 2, address);
    g77_bits(w, 4, 0, 32, row_stride);
    g77_bits(w, 5, 0, 32, header_bytes);
}
enum {
    G77_WRAP_REPEAT = 8,
    G77_WRAP_CLAMP = 9,
    G77_WRAP_BORDER = 11,
    G77_WRAP_MIRROR = 12,
    G77_WRAP_MIRROR_ONCE = 13
};
static inline void g77_sampler(g77_u32 *w, unsigned wrap, int linear, int normalized) {
    g77_bits(w, 0, 0, 4, 1);
    g77_bits(w, 0, 8, 4, wrap);
    g77_bits(w, 0, 12, 4, wrap);
    g77_bits(w, 0, 16, 4, wrap);
    /* Coordinates are rounded to 1/256 of a texel. Without a filter they must be cut off: the end of a texel would show the next. */
    g77_bits(w, 0, 21, 1, linear != 0);
    g77_bits(w, 0, 23, 1, 1);
    g77_bits(w, 0, 25, 1, normalized != 0);
    g77_bits(w, 0, 26, 1, 1);
    g77_bits(w, 0, 27, 2, linear ? 0 : 3);
}

/* normalized: coordinates 0..1, otherwise texels. border: white or black, opaque or transparent */
static inline void g77_sampler_state(g77_u32 *w, unsigned wrap_s, unsigned wrap_t, int min_linear,
                                     int mag_linear, int white, int opaque, int normalized) {
    g77_sampler(w, wrap_s, min_linear || mag_linear, normalized);
    w[0] &= ~(3u << 27);
    g77_bits(w, 0, 12, 4, 0);
    w[0] = (w[0] & ~(0xfffu << 8)) | G77_WRAP_CLAMP << 8 | wrap_t << 12 | wrap_s << 16;
    g77_bits(w, 0, 27, 1, !min_linear);
    g77_bits(w, 0, 28, 1, !mag_linear);
    if (white) g77_float(w, 4, 1.0f), g77_float(w, 5, 1.0f), g77_float(w, 6, 1.0f);
    if (opaque) g77_float(w, 7, 1.0f);
}

/* between two levels: 'linear' or the nearest one. The limits are in 1/256 of a level */
static inline void g77_sampler_levels(g77_u32 *w, int linear, unsigned min_lod, unsigned max_lod) {
    g77_bits(w, 0, 30, 2, linear ? 3 : 0);
    g77_bits(w, 1, 0, 13, min_lod);
    g77_bits(w, 1, 16, 13, max_lod);
}

/* After g77_sampler_levels(): up to n (2..16) samples along the longer axis of a pixel. Between two levels then the faster of the
 * two ways, as Mesa has it. */
static inline void g77_sampler_anisotropic(g77_u32 *w, unsigned n) {
    if (w[0] >> 30 == 3) w[0] = (w[0] & ~(3u << 30)) | 2u << 30;
    g77_bits(w, 2, 16, 5, n - 1);
    g77_bits(w, 2, 24, 2, 3);
}

/* ---- blending: 16 bytes per target. Equations: rgb | alpha << 12 | write mask << 28 ------------------ */
#define G77_BLEND_REPLACE 0xf0122122u
#define G77_BLEND_PREMULTIPLIED_OVER 0xf0d32d32u
static inline void g77_blend(g77_u32 *w, unsigned target, g77_u32 equation, int reads_destination, int opaque,
                             unsigned format, unsigned srgb) {
    g77_bits(w, 0, 0, 1, reads_destination != 0);
    g77_bits(w, 0, 9, 1, 1);
    g77_bits(w, 0, 10, 1, srgb);
    g77_bits(w, 0, 11, 1, 1);
    g77_bits(w, 1, 0, 32, equation);
    g77_bits(w, 2, 0, 2, opaque ? 1 : 2);
    g77_bits(w, 2, 3, 2, 3); /* 4 components */
    g77_bits(w, 2, 16, 4, target);
    g77_bits(w, 3, 0, 22, format);
}
static inline void g77_blend_off(g77_u32 *w) {
    g77_bits(w, 2, 0, 2, 3);
} /* the draw does not write this target */
static inline void g77_no_depth(g77_u32 *w) { /* always passes, never written */
    g77_bits(w, 0, 0, 4, 7);
    g77_bits(w, 0, 4, 3, 7);
    g77_bits(w, 0, 16, 3, 7);
    g77_bits(w, 4, 22, 1, 1);
    g77_bits(w, 4, 23, 2, 1); /* clamp to 0..1 */
    g77_bits(w, 4, 25, 2, 2); /* depth of the primitive */
    g77_bits(w, 4, 29, 3, 7);
}

struct g77_stencil_face {
    unsigned function, fail, depth_fail, pass; /* function as for depth; what to do: enum below */
    unsigned write_mask, compare_mask, reference;
};
enum {
    G77_STENCIL_KEEP,
    G77_STENCIL_REPLACE,
    G77_STENCIL_ZERO,
    G77_STENCIL_INVERT,
    G77_STENCIL_INCREMENT_WRAP,
    G77_STENCIL_DECREMENT_WRAP,
    G77_STENCIL_INCREMENT,
    G77_STENCIL_DECREMENT
};
struct g77_depth_state {
    unsigned function; /* 0 never, 1 less, 2 equal, 3 at most, 4 greater, 5 not equal, 6 at least, 7 always */
    int write, from_shader;
    int no_clip; /* as g77_draw.no_depth_clip: then the depth is clamped to the draw's z0 and z1 */
    int bias;
    float bias_units, bias_slope, bias_clamp;
    int stencil, stencil_from_shader;
    struct g77_stencil_face front, back;
};
static inline void g77_depth_state(g77_u32 *w, const struct g77_depth_state *d) {
    const struct g77_stencil_face *f[2] = {&d->front, &d->back};
    w[0] = 7; /* the type */
    for (unsigned i = 0; i < 2; i++) {
        g77_bits(w, 0, 4 + 12 * i, 3, d->stencil ? f[i]->function : 7);
        g77_bits(w, 0, 7 + 12 * i, 3, f[i]->fail);
        g77_bits(w, 0, 10 + 12 * i, 3, f[i]->depth_fail);
        g77_bits(w, 0, 13 + 12 * i, 3, f[i]->pass);
        g77_bits(w, 1, 8 * i, 8, f[i]->write_mask);
        g77_bits(w, 1, 16 + 8 * i, 8, f[i]->compare_mask);
        g77_bits(w, 2, 8 * i, 8, f[i]->reference);
    }
    g77_bits(w, 0, 30, 1, d->stencil_from_shader != 0);
    g77_bits(w, 0, 31, 1, d->stencil != 0);
    w[4] = 0;
    /* The job's near and far bits are about whole primitives, this one is about each pixel. */
    g77_bits(w, 4, 22, 1, !d->no_clip);
    g77_bits(w, 4, 23, 2, d->no_clip ? 2 : 1); /* clamp to z0..z1, or to 0..1 */
    g77_bits(w, 4, 25, 2, d->from_shader ? 3 : 2);
    g77_bits(w, 4, 27, 1, d->write != 0);
    g77_bits(w, 4, 28, 1, d->bias != 0);
    g77_bits(w, 4, 29, 3, d->function);
    g77_float(w, 5, d->bias_units);
    g77_float(w, 6, d->bias_slope);
    g77_float(w, 7, d->bias_clamp);
}

/* ---- a draw: vertices are shaded, binned and stored by the hardware ---------------------------------- */
enum { G77_POINTS = 1, G77_LINES = 2, G77_LINE_STRIP = 4, G77_TRIANGLES = 8, G77_TRIANGLE_STRIP = 10 };
enum { G77_EARLY = 0, G77_AS_IT_LIKES = 2, G77_LATE = 3 }; /* before the shader, or after it */
struct g77_draw {
    unsigned mode, first, vertices, instances;
    unsigned index_type; /* 0 none, 2: 16 bit, 3: 32 bit */
    int base_vertex;
    g77_u64 indices;
    unsigned varying_bytes;  /* 0: position only */
    int point_size;          /* the position shader writes one for each point, else: */
    float size;              /* of points, or the width of lines, in pixels. 0: 1 */
    float z0, z1;            /* near and far; with no_depth_clip what the depth is clamped to */
    unsigned samples_off;    /* a bit for each of 4 samples that is not written */
    unsigned x0, y0, x1, y1; /* scissor, inclusive */
    g77_u64 tiler, depth_stencil, blend;
    unsigned targets; /* blend descriptors */
    int opaque;       /* hides what is below it: earlier pixels may be killed */
    int discards;
    int restart; /* the highest index starts a new strip */
    int cull_front, cull_back, front_ccw;
    int no_depth_clip;        /* what lies before the near or behind the far plane is kept */
    int samples4, per_sample; /* 4 samples per pixel; and the shader runs for each of them */
    int alpha_to_coverage;
    int keep;              /* it writes memory: a later pixel in front of it must not stop it */
    g77_u64 count;         /* 0, or where the samples that pass are added: 64 bits for each core number */
    unsigned kill, update; /* when pixels are dropped, and depth and stencil written: enum below */
    struct g77_shader_env position, varying, fragment;
};
static inline int g77_is_line(unsigned mode) {
    return mode == G77_LINES || mode == G77_LINE_STRIP;
}
static inline void g77_malloc_vertex(g77_u32 *job, const struct g77_draw *d) {
    const int varying = d->varying_bytes != 0;
    g77_bits(job, 8, 0, 8, d->mode);
    g77_bits(job, 8, 8, 3, d->index_type);
    g77_bits(job, 8, 11, 2, d->point_size ? 2 : 0);    /* half floats, in the packets */
    g77_bits(job, 8, 15, 1, !g77_is_line(d->mode));    /* may rotate primitives */
    g77_bits(job, 8, 16, 2, d->no_depth_clip ? 0 : 3); /* near and far clipping */
    g77_bits(job, 8, 18, 1, varying);
    g77_bits(job, 8, 19, 1, d->restart && d->index_type);
    g77_bits(job, 9, 0, 32, d->index_type ? (g77_u32)d->base_vertex : d->first);
    g77_bits(job, 11, 0, 32, d->vertices);
    g77_bits(job, 12, 0, 32, d->instances);
    g77_bits(job, 13, 0, 16, d->varying_bytes + 16);
    g77_bits(job, 13, 16, 16, d->varying_bytes);
    g77_addr(job, 14, d->tiler);
    g77_bits(job, 26, 0, 16, d->x0);
    g77_bits(job, 26, 16, 16, d->y0);
    g77_bits(job, 27, 0, 16, d->x1);
    g77_bits(job, 27, 16, 16, d->y1);
    if (!d->point_size) g77_float(job, 28, d->size > 0 ? d->size : 1.0f);
    g77_addr(job, 30, d->indices);

    g77_u32 *w = job + 32;
    const int part = d->discards || d->alpha_to_coverage || d->samples_off; /* some of what is covered may stay as it was */
    g77_bits(w, 0, 0, 1, d->opaque && !part);
    g77_bits(w, 0, 1, 1, !d->keep);
    g77_bits(w, 0, 2, 2, d->kill);
    g77_bits(w, 0, 4, 2, d->update);
    g77_bits(w, 0, 13, 1, g77_is_line(d->mode)); /* ends as OpenGL and Metal have them, not a rectangle's */
    g77_bits(w, 0, 14, 2, d->count ? 3 : 0);
    g77_bits(w, 0, 16, 1, d->front_ccw);
    g77_bits(w, 0, 17, 1, d->cull_front);
    g77_bits(w, 0, 18, 1, d->cull_back);
    g77_bits(w, 0, 11, 1, d->samples4 && d->per_sample);
    g77_bits(w, 0, 19, 1, d->samples4 != 0);
    g77_bits(w, 0, 20, 1, part);
    g77_bits(w, 0, 22, 1, d->alpha_to_coverage != 0);
    g77_bits(w, 1, 0, 16, 0xffff & ~(d->samples_off * 0x1111));
    g77_bits(w, 1, 16, 8, (1u << d->targets) - 1);
    g77_bits(w, 2, 0, 1, 1); /* vertex packets */
    g77_float(w, 6, d->z0);
    g77_float(w, 7, d->z1);
    g77_addr(w, 10, d->depth_stencil);
    g77_bits(w, 12, 0, 4, d->targets);
    g77_addr(w, 12, d->blend);
    g77_addr(w, 14, d->count);
    g77_shader_env(w + 16, &d->fragment);
    g77_shader_env(job + 64, &d->position);
    if (varying) g77_shader_env(job + 80, &d->varying);
}
/* the first of the 3 draws at pre_frame_dcds: fills each tile before the primitives. w: 32 words */
static inline void g77_preload_draw(g77_u32 *w, unsigned targets, g77_u64 blend, g77_u64 depth_stencil,
                                    const struct g77_shader_env *fragment) {
    g77_bits(w, 0, 0, 2, 3); /* forward pixel kill, both ways. Kill and depth update: forced early (0) */
    g77_bits(w, 0, 9, 1, 1); /* what it writes is what memory holds */
    g77_bits(w, 1, 0, 16, 0xffff);
    g77_bits(w, 1, 16, 8, (1u << targets) - 1);
    g77_float(w, 7, 1.0f);
    g77_addr(w, 10, depth_stencil);
    g77_bits(w, 12, 0, 4, targets);
    g77_addr(w, 12, blend);
    g77_shader_env(w + 16, fragment);
}
/* the second of them: depth and stencil, which the shader emits. That is possible only late. */
static inline void g77_preload_depth_draw(g77_u32 *w, g77_u64 depth_stencil,
                                          const struct g77_shader_env *fragment) {
    g77_bits(w, 0, 1, 1, 1);
    g77_bits(w, 0, 2, 2, G77_LATE);
    g77_bits(w, 0, 4, 2, G77_LATE);
    g77_bits(w, 0, 9, 1, 1); /* what it writes is what memory holds */
    g77_bits(w, 1, 0, 16, 0xffff);
    g77_float(w, 7, 1.0f);
    g77_addr(w, 10, depth_stencil);
    g77_shader_env(w + 16, fragment);
}
/* either of the two, with 4 samples: its shader runs for each */
static inline void g77_preload_samples(g77_u32 *w) {
    g77_bits(w, 0, 11, 1, 1), g77_bits(w, 0, 19, 1, 1);
}
/* the third: reads the tile, so what is below it must not be killed for it. Runs for each pixel */
static inline void g77_average_draw(g77_u32 *w, unsigned targets, g77_u64 blend, g77_u64 depth_stencil,
                                    const struct g77_shader_env *fragment) {
    g77_preload_draw(w, targets, blend, depth_stencil, fragment);
    w[0] &= ~1u;
    g77_bits(w, 0, 19, 1, 1);
}
enum { G77_DRAW_WORDS = 32 };
#endif
