/* Render jobs of the Mali v9 back end, for the job manager.
 *
 * A job is two chains: the draws (one malloc-vertex job each: vertices are shaded, binned and kept by the
 * hardware), and one fragment job. mf_submit_cl carries the addresses of their first jobs in bcl_start and
 * rcl_start; the kernel runs the first in the vertex slot and the second in the fragment slot.
 *   bcl       the draws' jobs, one after the other
 *   indirect  what they point at. Nothing in it refers to the job, so mf_job_append copies only the jobs
 *   rcl       tiler context, framebuffer, fragment job, the draw that loads tiles
 * Memory that is not drawn on is left alone: a tile is loaded and stored only if a primitive touches it. */
#include "mfv9_private.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

enum {
    VERTEX_BUFFER = 8, /* entry of the buffer table behind the 8 of struct mf_draw */
    BUFFERS = VERTEX_BUFFER + 1,
    DRAWS_BYTES = 128 * 1024, /* 341 draws */
    INDIRECT_BYTES = 512 * 1024,
    RCL_BYTES = 8 * 1024,
    HEAP_BYTES = 2 * 1024 * 1024, /* tile lists, positions and varyings */
};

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

void mf_job_add_bo(struct mf_job *job, struct mf_bo *bo) {
    for (uint32_t i = 0; i < job->bo_count; i++)
        if (job->bos[i] == bo || (bo->handle && job->bos[i]->handle == bo->handle)) {
            if (!bo->no_sync) job->bos[i]->no_sync = false;
            return;
        }
    if (job->bo_count >= MF_MAX_JOB_BOS) {
        job->failed = true;
        return;
    }
    job->bos[job->bo_count++] = bo;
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
    (void)w, (void)h, (void)fmt;
    return 0;
}
void mf_surface_init_uif(struct mf_surface *s, struct mf_bo *bo, uint32_t offset_, uint32_t w, uint32_t h,
                         enum mf_format fmt) {
    mf_surface_init_raster(s, bo, offset_, w, h, (w * mf_format_cpp(fmt) + 63) & ~63u, fmt);
}
bool mf_tfu_raster_to_uif(struct mf_device *dev, const struct mf_surface *src, const struct mf_surface *dst,
                          struct mf_submit_tfu *out) {
    (void)dev, (void)src, (void)dst, (void)out;
    return false;
}

/* ---- begin ----------------------------------------------------------------------------------------- */
static bool target_fits(const struct mf_surface *s) {
    /* the hardware writes linear targets in units of 64 bytes */
    return s->bo && s->tiling == MF_TILING_RASTER && mfv9_format(s->format).ok && s->width && s->height &&
           s->width <= 65535 && s->height <= 65535 && !((s->bo->offset + s->offset) & 63) &&
           !(s->stride & 63);
}

bool mf_job_begin_pooled_mrt(struct mf_device *dev, struct mf_job *job, struct mf_job_pool *pool,
                             const struct mf_surface *color0, const struct mf_surface *color1,
                             enum mf_load_action load, const float clear_color[4]) {
    memset(job, 0, sizeof(*job));
    job->dev = dev;
    if (!color0 || !target_fits(color0) || (color1 && !target_fits(color1))) return false;
    job->layers = 1;
    job->color = *color0;
    job->has_color = true;
    if (color1) job->color1 = *color1, job->has_color1 = true;
    job->load = load;
    if (clear_color) memcpy(job->clear_color, clear_color, sizeof(job->clear_color));
    job->width = color0->width;
    job->height = color0->height;
    job->tile_w = job->tile_h = 16;
    job->draw_tiles_x = (job->width + 15) / 16;
    job->draw_tiles_y = (job->height + 15) / 16;
    struct mf_job_pool own = {0};
    if (!pool) pool = &own;
    job->pooled = pool != &own;
    if (!pool->bcl) pool->bcl = mf_bo_create(dev, pool->bcl_size ? pool->bcl_size : DRAWS_BYTES, "draws");
    if (!pool->indirect)
        pool->indirect =
            mf_bo_create(dev, pool->indirect_size ? pool->indirect_size : INDIRECT_BYTES, "indirect");
    if (!pool->rcl) pool->rcl = mf_bo_create(dev, RCL_BYTES, "fragment");
    if (!pool->tile_alloc) pool->tile_alloc = mf_bo_create_ex(dev, HEAP_BYTES, "tiler heap", false);
    job->bcl_bo = pool->bcl;
    job->indirect_bo = pool->indirect;
    job->rcl_bo = pool->rcl;
    job->tile_alloc = pool->tile_alloc;
    if (!job->bcl_bo || !job->rcl_bo || !job->indirect_bo || !job->tile_alloc) return false;
    cl_init(&job->bcl, job, job->bcl_bo);
    cl_init(&job->rcl, job, job->rcl_bo);
    cl_init(&job->indirect, job, job->indirect_bo);
    mf_job_add_bo(job, job->tile_alloc);
    mf_job_add_bo(job, job->color.bo);
    if (color1) mf_job_add_bo(job, job->color1.bo);
    return true;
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
    mf_bo_destroy(dev, pool->tile_alloc);
    memset(pool, 0, sizeof(*pool));
}
void mf_job_destroy(struct mf_job *job) {
    if (!job->pooled) {
        struct mf_job_pool own = {.bcl = job->bcl_bo,
                                  .rcl = job->rcl_bo,
                                  .indirect = job->indirect_bo,
                                  .tile_alloc = job->tile_alloc};
        mf_job_pool_finish(job->dev, &own);
    }
    job->bcl_bo = job->rcl_bo = job->indirect_bo = job->tile_alloc = NULL;
}

bool mf_job_has_room(const struct mf_job *job, uint32_t bcl_bytes, uint32_t indirect_bytes) {
    return !job->failed && offset(&job->bcl) + bcl_bytes < job->bcl.size &&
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
static struct mf_rect extent(const struct mf_job *job) {
    const struct mf_rect all = {0, 0, (int)job->width, (int)job->height};
    if (job->load != MF_LOAD_LOAD || !job->render_bbox_only) return all;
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
            const struct mf_bo *bo = buffer < 8 ? s->draw->ubo_bo[buffer] : NULL;
            const uint32_t place = bo ? s->draw->ubo_offset[buffer] + at : 0;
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
            if (p->sysval_words > A2M_SYS_FIRST_VERTEX) w[A2M_SYS_FIRST_VERTEX] = d->first_vertex;
        } else if (p->sysval_words) {
            for (uint32_t i = 0; i < g->targets && i < p->sysval_words; i++)
                w[A2M_SYS_RT_CONVERSION + i] = 0; /* set below: it depends on the job's targets */
            const struct mf_surface *c[2] = {&s->job->color, &s->job->color1};
            for (uint32_t i = 0; i < 2 && i < p->sysval_words; i++)
                if (!i || s->job->has_color1)
                    w[A2M_SYS_RT_CONVERSION + i] = mfv9_format(c[i]->format).tile_format;
        }
    }
    *e = (struct g77_shader_env){.resources = s->resources,
                                 .shader = varying ? g->varying_program_va : g->program_va,
                                 .thread_storage = s->storage,
                                 .fau = fau,
                                 .fau_count = (p->fau_words + 1) / 2};
    return true;
}

static uint64_t resources(struct mf_job *job, const struct mf_draw *d) {
    uint32_t buffers, attributes, table;
    uint32_t *b = take(&job->indirect, BUFFERS * 32, 64, &buffers);
    for (uint32_t i = 0; i < 8; i++) {
        struct mf_bo *bo = d->ubo_bo[i];
        if (!bo) continue;
        const uint32_t at = d->ubo_offset[i];
        g77_buffer(b + 8 * i, bo->offset + at,
                   bo->size == ~0u ? 1u << 30
                   : bo->size > at ? bo->size - at
                                   : 0);
        mf_job_add_bo(job, bo);
    }
    g77_buffer(b + 8 * VERTEX_BUFFER, d->vb.bo->offset + d->vb.offset, d->vb.bo->size - d->vb.offset);
    mf_job_add_bo(job, d->vb.bo);
    const struct mf_render_pipeline *p = d->pipeline;
    uint32_t *a = take(&job->indirect, p->num_vattrs * 32, 64, &attributes);
    for (uint32_t i = 0; i < p->num_vattrs; i++)
        g77_attribute(a + 8 * i, mfv9_float_format(p->vattr_components[i]), d->attr_offsets[i], d->vb.stride,
                      A2M_TABLE_BUFFER, VERTEX_BUFFER);
    uint32_t textures = 0, samplers = 0, planes;
    if (d->num_textures) {
        uint32_t *tx = take(&job->indirect, d->num_textures * 32, 64, &textures);
        uint32_t *pl = take(&job->indirect, d->num_textures * 32, 64, &planes);
        uint32_t *sm = take(&job->indirect, d->num_textures * 32, 64, &samplers);
        for (uint32_t i = 0; i < d->num_textures; i++) { /* linear memory; coordinates in texels */
            const struct mf_surface *x = d->textures[i].surface;
            const struct mfv9_format f = mfv9_format(x->format);
            if (!f.ok) job->failed = true;
            g77_plane_linear(pl + 8 * i, x->bo->offset + x->offset, x->stride, x->height, f.clump);
            g77_texture_2d(tx + 8 * i, x->width, x->height, f.texture, planes + 32 * i);
            g77_sampler(sm + 8 * i, G77_WRAP_CLAMP, d->textures[i].linear_filter, 0);
            mf_job_add_bo(job, x->bo);
        }
    }
    uint32_t *t = take(&job->indirect, A2M_TABLE_SLOTS * 16, 64, &table);
    if (d->num_textures) {
        g77_resource(t + 4 * A2M_TABLE_TEXTURE, textures, d->num_textures * 32);
        g77_resource(t + 4 * A2M_TABLE_SAMPLER, samplers, d->num_textures * 32);
    }
    g77_resource(t + 4 * A2M_TABLE_BUFFER, buffers, BUFFERS * 32);
    g77_resource(t + 4 * A2M_TABLE_ATTR, attributes, p->num_vattrs * 32);
    return table | A2M_TABLE_SLOTS;
}

bool mf_job_draw(struct mf_job *job, const struct mf_draw *d) {
    const struct mf_render_pipeline *p = d->pipeline;
    const uint32_t targets = job->has_color1 ? 2 : 1;
    if (job->failed || !p->vs.bo || !p->fs.bo) return false;
    /* What the compositor does not use. The general renderer needs the rest of struct mf_draw. */
    if (d->index_bo || d->instance_count > 1 || d->depth_enable || d->stencil_enable || d->cull_mode ||
        d->rt || d->ubos || d->num_textures > 4 || d->prim_type > MF_PRIM_TRIANGLE_STRIP ||
        p->num_vattrs > 16)
        return false;

    /* pixels it can touch */
    uint32_t x0 = clip(floorf(d->vp_x), job->width), y0 = clip(floorf(d->vp_y), job->height);
    uint32_t x1 = clip(ceilf(d->vp_x + d->vp_w), job->width),
             y1 = clip(ceilf(d->vp_y + d->vp_h), job->height);
    if (d->has_scissor) {
        if (d->sc_x0 > x0) x0 = d->sc_x0;
        if (d->sc_y0 > y0) y0 = d->sc_y0;
        if (d->sc_x1 < x1) x1 = d->sc_x1;
        if (d->sc_y1 < y1) y1 = d->sc_y1;
    }
    job->draw_count++;
    if (x0 >= x1 || y0 >= y1 || !d->vertex_count) return true;

    /* blending, and the shader that goes with it */
    const struct mf_shader *fs = &p->fs;
    uint32_t blend_va, *blend = NULL;
    bool opaque = true;
    struct {
        uint32_t equation;
        bool reads, opaque, off;
    } eq[2];
    for (uint32_t i = 0; i < targets; i++) {
        const struct mfv9_format f = mfv9_format(i ? job->color1.format : job->color.format);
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
        const bool is_float = f.internal == G77_INTERNAL_RGBA16F;
        if (!mfv9_blend_equation(&b, is_float, &eq[i].equation, &eq[i].reads, &eq[i].opaque)) {
            fs = mfv9_blend_variant(job->dev, fs, i, &b);
            if (!fs) return false;
            eq[i].equation = G77_BLEND_REPLACE;
            eq[i].reads = false;
            eq[i].opaque = true;
        }
        /* with a second target that only the last draw writes, the others do not have an output for it */
        eq[i].off = i >= mfv9_program(&p->fs)->targets;
        opaque = opaque && eq[i].opaque && !eq[i].off;
    }
    const struct mfv9_program *vp = mfv9_program(&p->vs), *fp = mfv9_program(fs);
    blend = take(&job->indirect, targets * 16, 16, &blend_va);
    for (uint32_t i = 0; i < targets; i++) {
        const struct mfv9_format f = mfv9_format(i ? job->color1.format : job->color.format);
        if (eq[i].off)
            g77_blend_off(blend + 4 * i);
        else
            g77_blend(blend + 4 * i, i, eq[i].equation, eq[i].reads, eq[i].opaque, f.tile_format, 0);
    }

    struct draw_state s = {.job = job, .draw = d};
    uint32_t va, depth;
    s.resources = resources(job, d);
    uint32_t *storage = take(&job->indirect, 32, 64, &va);
    g77_no_local_storage(storage);
    if (fp->p.tls_size) {
        struct mf_bo *stack = mfv9_stack(job->dev, fp->p.tls_size, storage);
        if (!stack) return false;
        mf_job_add_bo(job, stack);
    }
    s.storage = va;
    g77_no_depth(take(&job->indirect, 32, 32, &depth));
    struct g77_draw g = {
        .mode = d->prim_type == MF_PRIM_TRIANGLES ? G77_TRIANGLES : G77_TRIANGLE_STRIP,
        .first = d->first_vertex,
        .vertices = d->vertex_count,
        .instances = 1,
        .varying_bytes = vp->varying_bytes,
        .x0 = x0,
        .y0 = y0,
        .x1 = x1 - 1,
        .y1 = y1 - 1,
        .depth_stencil = depth,
        .blend = blend_va,
        .targets = targets,
        .opaque = opaque && !fp->p.reads_tile,
        .discards = fp->p.can_discard,
        /* .tiler: mf_job_end */
    };
    if (!environment(&s, &g.position, &p->vs, false) || !environment(&s, &g.fragment, fs, false))
        return false;
    if (vp->varying_bytes) {
        g.varying = g.position;
        g.varying.shader = vp->varying_program_va;
    }
    mf_job_add_bo(job, p->vs.bo);
    mf_job_add_bo(job, fs->bo);
    uint32_t *j = take(&job->bcl, G77_MALLOC_VERTEX_WORDS * 4, G77_JOB_ALIGN, &va);
    g77_malloc_vertex(j, &g);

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
    if (dst->failed || src->failed || dst->color1_store || (dst->has_color1 && !dst->color1_out) ||
        (src->has_color1 != dst->has_color1) || !same_target(&dst->color, &src->color))
        return false;
    const uint32_t bytes = offset(&src->bcl);
    if (!src->draw_count) return true;
    struct mf_bo *fresh[MF_MAX_JOB_BOS];
    uint32_t nfresh = 0;
    for (uint32_t i = 0; i < src->bo_count; i++) {
        struct mf_bo *bo = src->bos[i];
        bool have = bo == src->bcl_bo || bo == src->rcl_bo || bo == src->tile_alloc;
        for (uint32_t k = 0; k < dst->bo_count && !have; k++)
            have = dst->bos[k] == bo || (bo->handle && dst->bos[k]->handle == bo->handle);
        if (!have) fresh[nfresh++] = bo;
    }
    if (dst->bo_count + nfresh > MF_MAX_JOB_BOS || !mf_job_has_room(dst, bytes + 1024, 4096)) return false;
    for (uint32_t i = 0; i < src->bo_count;
         i++) { /* known ones: a CPU write either job knows of, the larger size */
        struct mf_bo *bo = src->bos[i];
        if (bo == src->bcl_bo || bo == src->rcl_bo || bo == src->tile_alloc) continue;
        for (uint32_t k = 0; k < dst->bo_count; k++) {
            struct mf_bo *have = dst->bos[k];
            if (have != bo && !(bo->handle && have->handle == bo->handle)) continue;
            if (!bo->no_sync) have->no_sync = false;
            if (bo->size != ~0u && (have->size == ~0u || bo->size > have->size)) have->size = bo->size;
        }
    }
    for (uint32_t i = 0; i < nfresh; i++)
        dst->bos[dst->bo_count++] = fresh[i];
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
    return true;
}

/* The snapshot has the target's own pitch: columns stay apart, and the memory for it is the size of the
 * target. mask[0..3] hold the rectangle. */
bool mf_job_snapshot_plan(const struct mf_job *job, const struct mf_rect *rects, uint32_t n,
                          struct mf_snapshot *plan) {
    memset(plan, 0, sizeof(*plan));
    if (job->failed || job->load != MF_LOAD_LOAD || !job->render_bbox_only ||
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
static uint32_t half(float f) {
    union {
        __fp16 h;
        uint16_t u;
    } v = {.h = (__fp16)f};
    return v.u;
}
/* the clear value as the tile buffer holds it */
static void clear_words(const struct mfv9_format *f, const float c[4], uint32_t w[4]) {
    if (f->internal == G77_INTERNAL_RGBA16F) {
        w[0] = half(c[0]) | half(c[1]) << 16;
        w[1] = half(c[2]) | half(c[3]) << 16;
        w[2] = w[0];
        w[3] = w[1];
        return;
    }
    uint32_t v = 0;
    if (f->raw)
        v = (uint32_t)c[0];
    else
        for (int i = 0; i < 4; i++) {
            const float x = c[i] > 0 ? c[i] < 1 ? c[i] : 1 : 0;
            v |= (uint32_t)(x * 255.0f + 0.5f) << 8 * i;
        }
    if (f->tile_bytes == 1) v = (v & 0xff) * 0x01010101u;
    if (f->tile_bytes == 2) v = (v & 0xffff) * 0x00010001u;
    w[0] = w[1] = w[2] = w[3] = v;
}

/* the draw that puts the old contents into a tile; 0: failed */
static uint32_t preload(struct mf_job *job, uint32_t targets, const struct mfv9_format f[2],
                        const struct mf_surface *c[2]) {
    const struct mf_shader *sh =
        mfv9_preload_shader(job->dev, targets, (uint32_t)f[0].raw | (targets > 1 && f[1].raw) << 1);
    if (!sh) return 0;
    const struct mfv9_program *g = mfv9_program(sh);
    uint32_t planes, textures, samplers, table, storage, blend, depth, fau = 0, draw;
    uint32_t *p = take(&job->rcl, targets * 32, 64, &planes);
    uint32_t *t = take(&job->rcl, targets * 32, 64, &textures);
    uint32_t *b = take(&job->rcl, targets * 16, 16, &blend);
    for (uint32_t i = 0; i < targets; i++) {
        g77_plane_linear(p + 8 * i, c[i]->bo->offset + c[i]->offset, c[i]->stride, c[i]->height, f[i].clump);
        g77_texture_2d(t + 8 * i, c[i]->width, c[i]->height, f[i].texture, planes + 32 * i);
        g77_blend(b + 4 * i, i, G77_BLEND_REPLACE, 0, 1, f[i].tile_format, 0);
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
    g77_preload_draw(take(&job->rcl, 3 * G77_DRAW_WORDS * 4, 128, &draw), targets, blend, depth, &e);
    mf_job_add_bo(job, sh->bo);
    return draw;
}

bool mf_job_end(struct mf_job *job, struct mf_submit_cl *submit) {
    memset(submit, 0, sizeof(*submit));
    if (job->failed) return false;
    struct mf_rect r = extent(job);
    if (r.x1 <= r.x0 || r.y1 <= r.y0)
        r = (struct mf_rect){0, 0, 1, 1}; /* nothing drawn: one tile, left as it is */
    const uint32_t targets = job->has_color1 ? 2 : 1,
                   draws = offset(&job->bcl) / (G77_MALLOC_VERTEX_WORDS * 4);
    const struct mf_surface *from[2] = {&job->color, &job->color1};
    const struct mf_surface *to[2] = {job->has_store_to ? &job->store_to : &job->color, &job->color1};
    const struct mfv9_format f[2] = {mfv9_format(job->color.format),
                                     mfv9_format(job->has_color1 ? job->color1.format : job->color.format)};

    uint32_t heap, tiler = 0, samples, fbd, va;
    if (draws) {
        g77_tiler_heap(take(&job->rcl, G77_HEAP_WORDS * 4, 64, &heap), job->tile_alloc->offset,
                       job->tile_alloc->size);
        g77_tiler(take(&job->rcl, G77_TILER_WORDS * 4, 64, &tiler), job->width, job->height, 0xff, heap);
    }
    g77_sample_table(take(&job->rcl, 256, 64, &samples));
    struct g77_target t[2] = {0};
    for (uint32_t i = 0; i < targets; i++) {
        t[i] = (struct g77_target){.base = to[i]->bo->offset + to[i]->offset,
                                   .row_stride = to[i]->stride,
                                   .internal = f[i].internal,
                                   .writeback = f[i].writeback,
                                   .swizzle = f[i].swizzle,
                                   .tile_bytes_per_pixel = f[i].tile_bytes,
                                   .clear = job->load == MF_LOAD_CLEAR,
                                   /* the twin of the picture is written by the last draw, or not at all */
                                   .discard =
                                       i && (job->has_store_to || (job->color1_out && !job->color1_store))};
        clear_words(&f[i], job->clear_color, t[i].clear_color);
    }
    const uint32_t loads = job->color1_out ? 1 : targets;
    uint32_t dcds = 0;
    if (job->load == MF_LOAD_LOAD && draws && !(dcds = preload(job, loads, f, from))) return false;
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
        .preload = dcds != 0,
        .targets = t,
        .target_count = targets};
    const uint32_t tag =
        g77_framebuffer(take(&job->rcl, (G77_FRAMEBUFFER_WORDS + 2 * G77_TARGET_WORDS) * 4, 64, &fbd), &fb);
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
    submit->qma = job->tile_alloc->offset;
    submit->qms = job->tile_alloc->size;

    uint64_t synced = 0, skipped = 0;
    for (uint32_t i = 0; i < job->bo_count; i++) {
        const struct mf_bo *b = job->bos[i];
        const uint64_t bytes = b->size != ~0u ? b->size : 0;
        const bool mapped = b->map || b->client_mapped;
        submit->bo_handles[i] = b->handle;
        if (b->no_sync) {
            submit->bo_nosync_mask |= 1ull << i;
            if (mapped) skipped += bytes;
            if (mapped && b->size >= 65536u && b->size != ~0u) submit->prefer_userspace_sync = true;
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
