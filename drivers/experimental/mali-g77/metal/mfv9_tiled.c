// SPDX-License-Identifier: MIT
/* Textures in tiles, for the Mali-G77.
 *
 * In rows, the pixels above and below another one are a whole row away in memory. A sample reads up to four pixels of two rows,
 * and a tile of the picture samples a patch of the texture that is about as high as wide, turned or not, so most of each cache
 * line that is read for it goes unused. The hardware knows two layouts without that fault:
 *   tiles    16x16 pixels one after the other, in the order that Mesa calls u-interleaved. For all formats.
 *   AFBC     the same blocks, compressed without loss, each with a header of 16 bytes. On this GPU for 8 and 10 bits per component.
 * Both can be written by a fragment job. So a copy is a chain of such jobs, one for each level of each face, without any vertices:
 * the draw that loads a tile (mfv9_preload_shader) reads the rows, and the tile is stored in the new layout.
 *
 * The layouts and what the descriptors want for them follow Mesa's src/panfrost/lib (pan_mod.c, pan_afbc.h, pan_desc.c, pan_texture.c;
 * MIT license; Copyright (C) 2018-2019 Alyssa Rosenzweig, (C) 2019-2025 Collabora, Ltd.). tests/g77/tiled_test.c compares the two. */
#include "mfv9_tiled.h"
#include "mfv9_private.h"
#include "mfv3d_iokit.h"

#include <string.h>

enum { BLOCK = 16, ALIGN = 128, HEADER = 16, MOST_BYTES = 256 << 20 };

struct level {
    uint32_t at, stride,
        rows; /* from the start of the face; from one row of blocks to the next; so many of these */
    uint32_t header, bytes; /* AFBC: all headers; and everything */
    uint32_t width, height;
};

/* The format that a compressed copy is made in: the same bits, as numbers that pass through the tile buffer unchanged. */
static bool compressed_as(enum mf_format f, enum mf_format *as, struct g77_afbc *a) {
    switch (f) {
    case MF_FORMAT_R8_UNORM:
        *as = MF_FORMAT_R8_UNORM, *a = (struct g77_afbc){.mode = G77_AFBC_R8};
        return true;
    case MF_FORMAT_RG8_UNORM:
        *as = MF_FORMAT_RG8_UNORM, *a = (struct g77_afbc){.mode = G77_AFBC_RG8};
        return true;
    case MF_FORMAT_RGBA8_UNORM:
    case MF_FORMAT_BGRA8_UNORM:
    case MF_FORMAT_RGBA8_SRGB:
    case MF_FORMAT_BGRA8_SRGB:
        *as = MF_FORMAT_RGBA8_UNORM, *a = (struct g77_afbc){.mode = G77_AFBC_RGBA8, .ytr = 1};
        return true;
    case MF_FORMAT_RGB10A2_UNORM:
    case MF_FORMAT_BGR10A2_UNORM:
        *as = MF_FORMAT_RGB10A2_UNORM, *a = (struct g77_afbc){.mode = G77_AFBC_RGB10A2, .ytr = 1};
        return true;
    default:
        return false;
    }
}

enum mf_tiling mfv9_tiled_kind(enum mf_format format, uint32_t width, uint32_t height, bool compressed) {
    const struct mfv9_format f = mfv9_format(format);
    enum mf_format as;
    struct g77_afbc a;
    /* Blocks of compressed pixels lie in tiles of their own size, which no target of this size writes. */
    if (f.side > 1) return MF_TILING_RASTER;
    if (!f.ok || f.astc8 || !f.cpp || f.cpp & (f.cpp - 1) || f.cpp > 16 || width < BLOCK || height < BLOCK)
        return MF_TILING_RASTER;
    return compressed && compressed_as(format, &as, &a) ? MF_TILING_MALI_AFBC : MF_TILING_MALI;
}

static struct level level_of(const struct mf_surface *s, uint32_t l) {
    const uint32_t cpp = mfv9_format(s->format).cpp;
    struct level v = {0};
    for (uint32_t i = 0;; i++) {
        v.width = s->width >> i ? s->width >> i : 1;
        v.height = s->height >> i ? s->height >> i : 1;
        const uint32_t across = (v.width + BLOCK - 1) / BLOCK;
        v.rows = (v.height + BLOCK - 1) / BLOCK;
        if (s->tiling == MF_TILING_MALI_AFBC) {
            v.stride = across * HEADER;
            v.header = v.stride * v.rows;
            v.bytes = ((v.header + ALIGN - 1) & ~(ALIGN - 1u)) + across * v.rows * BLOCK * BLOCK * cpp;
        } else {
            v.stride = across * BLOCK * BLOCK * cpp;
            v.bytes = v.stride * v.rows;
        }
        if (i == l) return v;
        v.at += (v.bytes + ALIGN - 1) & ~(ALIGN - 1u);
    }
}

uint32_t mfv9_tiled_layout(struct mf_surface *s) {
    const uint32_t levels = s->levels > 1 ? s->levels : 1;
    if ((uint64_t)s->width * s->height * mfv9_format(s->format).cpp > MOST_BYTES / 16) return 0;
    const struct level last = level_of(s, levels - 1);
    s->stride = last.at + ((last.bytes + ALIGN - 1) & ~(ALIGN - 1u));
    s->offset = 0;
    s->level_at = s->level_stride = NULL;
    return s->stride * (s->cube ? 6 : 1);
}

void mfv9_tiled_planes(const struct mf_surface *s, uint32_t *planes) {
    enum mf_format as;
    struct g77_afbc a;
    const bool compressed = s->tiling == MF_TILING_MALI_AFBC && compressed_as(s->format, &as, &a);
    const uint32_t clump = mfv9_format(s->format).clump, levels = s->levels > 1 ? s->levels : 1;
    for (uint32_t face = 0; face < (s->cube ? 6u : 1u); face++)
        for (uint32_t l = 0; l < levels; l++, planes += 8) {
            const struct level v = level_of(s, l);
            const uint32_t at = s->bo->offset + s->offset + face * s->stride + v.at;
            if (compressed)
                g77_plane_afbc(planes, at, v.stride, v.header, v.bytes, &a);
            else
                g77_plane_tiles(planes, at, v.stride, v.rows, clump);
        }
}

/* ---- the copy --------------------------------------------------------------------------------------- */
/* what one level takes: the three draws, of which the first is there; framebuffer; the job; plane and texture; the tables */
enum {
    DRAWS = 3 * G77_DRAW_WORDS * 4,
    FRAME = (G77_FRAMEBUFFER_WORDS + G77_TARGET_WORDS) * 4,
    TABLE = (A2M_TABLE_SLOTS * 16 + 63) & ~63,
    EACH = ((DRAWS + 127) & ~127) + ((FRAME + 127) & ~127) + G77_JOB_WORDS * 4 + 64 + TABLE,
    SHARED = 256 /* samples */ + 64 /* blending, sampler */ + 64 /* storage, depth */ + 512 /* constants */
};
_Static_assert(!(EACH % 64), "the parts are aligned");

static uint32_t pictures(const struct mf_surface *s) {
    return (s->levels > 1 ? s->levels : 1) * (s->cube ? 6 : 1);
}
uint32_t mfv9_tiled_job_bytes(const struct mf_surface *to) {
    return SHARED + pictures(to) * ((EACH + 127) & ~127);
}

static uint32_t *part(struct mf_bo *mem, uint32_t *at, uint32_t bytes, uint32_t *va) {
    *va = mem->offset + *at;
    uint32_t *w = (uint32_t *)((uint8_t *)mem->map + *at);
    *at += bytes;
    return w;
}
static void name(struct mf_submit_cl *out, struct mf_bo *bo, bool reads) {
    const uint32_t i = out->bo_handle_count++;
    out->bo_handles[i] = bo->handle;
    out->bo_bytes[i] = bo->size != ~0u ? bo->size : 0;
    if (bo->used && bo->map) out->bo_filled[i] = bo->map, out->bo_used[i] = bo->used;
    if (!bo->no_sync) return;
    mf_bo_mark(out->bo_nosync_mask, i);
    if (reads) mf_bo_mark(out->bo_reads_mask, i);
}

bool mfv9_tiled_job(struct mf_device *dev, const struct mf_surface *from, const struct mf_surface *to,
                    struct mf_bo *mem, uint32_t at, struct mf_submit_cl *out) {
    static const enum mf_format same[] = {MF_FORMAT_R8_UINT, MF_FORMAT_R16_UINT, MF_FORMAT_R32_UINT,
                                          MF_FORMAT_RG32_UINT, MF_FORMAT_RGBA32_UINT};
    const uint32_t levels = to->levels > 1 ? to->levels : 1, count = pictures(to);
    enum mf_format as = same[mfv9_format(to->format).clump];
    struct g77_afbc a = {0};
    const bool compressed = to->tiling == MF_TILING_MALI_AFBC;
    if (compressed && !compressed_as(to->format, &as, &a)) return false;
    const struct mfv9_format f = mfv9_format(as);
    const struct mf_shader *sh = mfv9_preload_shader(dev, 1, f.bits, false);
    if (!sh) return false;
    const struct mfv9_program *g = mfv9_program(sh);
    if (g->p.fau_words * 4 > 512 || g->p.tls_size) return false;

    memset(out, 0, sizeof(*out));
    uint32_t samples, blend, sampler, storage, depth, fau;
    g77_sample_table(part(mem, &at, 256, &samples), 0);
    g77_blend(part(mem, &at, 32, &blend), 0, G77_BLEND_REPLACE, 0, 1, f.tile_format, 0);
    g77_sampler(part(mem, &at, 32, &sampler), G77_WRAP_CLAMP, 0, 0);
    g77_no_local_storage(part(mem, &at, 32, &storage));
    g77_no_depth(part(mem, &at, 32, &depth));
    memcpy(part(mem, &at, 512, &fau), g->p.fau, g->p.fau_words * 4);
    for (uint32_t i = 0; i < count; i++) {
        const uint32_t l = i % levels, face = i / levels;
        const struct level v = level_of(to, l);
        const uint32_t stride = l ? from->level_stride[l] : from->stride;
        const uint32_t rows =
            from->bo->offset + (l ? from->level_at[l] : from->offset) + face * stride * v.height;
        uint32_t draws, frame, job, plane, texture, table;
        at = (at + 127) & ~127u;
        uint32_t *d = part(mem, &at, (DRAWS + 127) & ~127, &draws);
        uint32_t *w = part(mem, &at, (FRAME + 127) & ~127, &frame);
        uint32_t *j = part(mem, &at, G77_JOB_WORDS * 4, &job);
        g77_plane_linear(part(mem, &at, 32, &plane), rows, stride, v.height, f.clump);
        g77_texture_2d(part(mem, &at, 32, &texture), v.width, v.height, f.texture, plane);
        uint32_t *t = part(mem, &at, TABLE, &table);
        g77_resource(t + 4 * A2M_TABLE_SAMPLER, sampler, 32);
        g77_resource(t + 4 * A2M_TABLE_TEXTURE, texture, 32);
        const struct g77_shader_env e = {.resources = table | A2M_TABLE_SLOTS,
                                         .shader = g->program_va,
                                         .thread_storage = storage,
                                         .fau = g->p.fau_words ? fau : 0,
                                         .fau_count = (g->p.fau_words + 1) / 2};
        g77_preload_draw(d, 1, blend, depth, &e);
        const struct g77_target target = {
            .base = to->bo->offset + to->offset + face * to->stride + v.at,
            .row_stride = v.stride,
            .layout = compressed ? G77_AFBC : G77_TILES,
            .afbc = {.mode = a.mode, .ytr = a.ytr, .body = (v.header + ALIGN - 1) & ~(ALIGN - 1u)},
            .internal = f.internal,
            .writeback = f.writeback,
            .swizzle = f.swizzle,
            .tile_bytes_per_pixel = f.tile_bytes,
            .all_tiles = 1};
        const struct g77_framebuffer fb = {.width = v.width,
                                           .height = v.height,
                                           .x1 = v.width - 1,
                                           .y1 = v.height - 1,
                                           .sample_table = samples,
                                           .pre_frame_dcds = draws,
                                           .preload = 2, /* no primitives: in every tile */
                                           .targets = &target,
                                           .target_count = 1};
        const uint32_t tag = g77_framebuffer(w, &fb);
        const uint32_t next = job + ((EACH + 127) & ~127);
        g77_job_header(j, G77_JOB_FRAGMENT, i + 1, 0, 0, 0, i + 1 < count ? next : 0);
        g77_fragment(j, 0, 0, v.width - 1, v.height - 1, frame | tag);
        if (!i) out->rcl_start = job;
        out->rcl_end = job + G77_JOB_WORDS * 4;
    }
    name(out, from->bo, true);
    name(out, to->bo, false);
    name(out, mem, false);
    name(out, sh->bo, true);
    return true;
}
