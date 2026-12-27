/* What general render passes need beside mfv9_job.c and mfv9_shader.c: pipelines from Metal's functions (mfcs/render_*.inc).
 *
 * Refused, so that the caller draws by other means: depth and stencil, multisampling, layers, points and lines, counters
 * of visible pixels, and what mf_pipeline_compile_fs_targets_cb() lists. */
#include "mfv9_private.h"

#include <string.h>

#include "compiler/nir/nir.h"
#include "util/ralloc.h"

/* ---- formats --------------------------------------------------------------------------------------- */
bool mf_format_is_int(enum mf_format f) {
    return mfv9_format(f).ok && mfv9_format(f).raw;
}
uint32_t mf_format_norm(enum mf_format f) {
    (void)f; /* the tile buffer holds none as integers that the shader would have to convert */
    return 0;
}
bool mf_format_tlb_resolvable(enum mf_format f) {
    return mfv9_format(f).ok && mfv9_format(f).tile_format && !mfv9_format(f).raw && f != MF_FORMAT_R32F &&
           f != MF_FORMAT_RGBA32F;
}
/* Smaller levels are read from memory by the shader (tmu_forbidden_mask). */
bool mf_miptree_layout(struct mf_miptree *mt, uint32_t width, uint32_t height, enum mf_format fmt, uint32_t levels) {
    (void)mt, (void)width, (void)height, (void)fmt, (void)levels;
    return false;
}
void mf_surface_init_miptree_level(struct mf_surface *s, struct mf_bo *bo, uint32_t base, const struct mf_miptree *mt,
                                   uint32_t level, enum mf_format fmt) {
    (void)bo, (void)base, (void)mt, (void)level, (void)fmt;
    memset(s, 0, sizeof(*s));
}

/* ---- pipelines: see mfv9_shader.c ------------------------------------------------------------------- */
void mf_vs_prepare(nir_shader *vs) {
    (void)vs;
}
bool mf_pipeline_compile_cs(struct mf_device *dev, nir_shader *vs, struct mf_shader *cs, FILE *log) {
    (void)dev, (void)log;
    ralloc_free(vs);
    memset(cs, 0, sizeof(*cs));
    return true;
}
bool mf_vs_compile_for_inputs(struct mf_device *dev, nir_shader *vs, const struct mf_fs_inputs *in,
                              struct mf_shader *out, FILE *log) {
    (void)dev, (void)in, (void)log;
    ralloc_free(vs);
    memset(out, 0, sizeof(*out));
    return false;
}
bool mf_pipeline_fs_inputs_equal(const struct mf_render_pipeline *p, const struct mf_fs_inputs *in) {
    (void)p, (void)in;
    return false;
}
bool mf_pipeline_finish_vertex(struct mf_device *dev, struct mf_shader *cs, struct mf_shader *vs,
                               struct mf_render_pipeline *out, FILE *log) {
    (void)cs, (void)vs, (void)log;
    mf_pipeline_destroy(dev, out);
    return false;
}
bool mf_pipeline_vs_compatible(const struct mf_render_pipeline *lender, const struct mf_render_pipeline *p) {
    (void)lender, (void)p;
    return false;
}
bool mf_pipeline_borrow_vs(struct mf_device *dev, struct mf_render_pipeline *out, const struct mf_render_pipeline *lender,
                           FILE *log) {
    (void)lender, (void)log;
    mf_pipeline_destroy(dev, out);
    return false;
}
bool mf_pipeline_compile_layered_vertex(struct mf_device *dev, nir_shader *vs, uint8_t gs_prim,
                                        struct mf_render_pipeline *out, FILE *log) {
    (void)gs_prim;
    if (log) fprintf(log, "mfv9: layers: not on this GPU\n");
    ralloc_free(vs);
    mf_pipeline_destroy(dev, out);
    return false;
}

/* ---- jobs ------------------------------------------------------------------------------------------- */
void mf_job_new_part(struct mf_job *job) {
    (void)job; /* every draw brings all of its state */
}
bool mf_job_copy_rt0(struct mf_job *job, const struct mf_surface *dst) {
    (void)job, (void)dst;
    return false;
}
void mf_job_set_zs_targets(struct mf_job *job, const struct mf_zs_target targets[2], enum mf_format format,
                           float clear_depth, uint8_t clear_stencil) {
    (void)targets, (void)format, (void)clear_depth, (void)clear_stencil;
    job->failed = true;
}
void mf_job_count_samples(struct mf_job *job, struct mf_bo *bo, uint32_t offset) {
    (void)offset;
    if (bo) job->failed = true;
}
struct mf_rect mf_job_touched(const struct mf_job *job) {
    struct mf_rect r = {(int)job->bb_x0 & ~15, (int)job->bb_y0 & ~15, ((int)job->bb_x1 + 15) & ~15,
                        ((int)job->bb_y1 + 15) & ~15};
    if (r.x1 > (int)job->width) r.x1 = (int)job->width;
    if (r.y1 > (int)job->height) r.y1 = (int)job->height;
    return r;
}
uint32_t mf_job_draw_new_bos(const struct mf_job *job, const struct mf_draw *d) {
    const struct mf_bo *all[128 + 2 * MF_MAX_DRAW_TEXTURES];
    uint32_t n = 0, fresh = 0;
    for (uint32_t i = 0; i < (d->ubos ? d->ubo_count : 8) && i < 96; i++)
        all[n++] = d->ubos ? d->ubos[i] : d->ubo_bo[i];
    for (uint32_t i = 0; i < d->num_textures && i < MF_MAX_DRAW_TEXTURES; i++)
        all[n++] = d->textures[i].surface ? d->textures[i].surface->bo : NULL;
    for (uint32_t i = 0; i < 4; i++)
        all[n++] = d->extra_vbs[i].bo;
    all[n++] = d->vb.bo;
    all[n++] = d->index_bo;
    all[n++] = d->pipeline->vs.bo;
    all[n++] = d->pipeline->fs.bo;
    for (uint32_t i = 0; i < n; i++) {
        bool have = !all[i];
        for (uint32_t k = 0; k < i && !have; k++)
            have = all[k] && (all[k] == all[i] || (all[i]->handle && all[k]->handle == all[i]->handle));
        for (uint32_t k = 0; k < job->bo_count && !have; k++)
            have = job->bos[k] == all[i] || (all[i]->handle && job->bos[k]->handle == all[i]->handle);
        fresh += !have;
    }
    return fresh + 1; /* the stacks */
}

/* ---- translations on disk: not yet, every process makes its own ------------------------------------- */
void *mf_air_cache_read(struct mf_device *dev, const uint8_t digest[32], size_t *n) {
    (void)dev, (void)digest;
    *n = 0;
    return NULL;
}
void mf_air_cache_write(struct mf_device *dev, const uint8_t digest[32], const void *data, size_t n) {
    (void)dev, (void)digest, (void)data, (void)n;
}
