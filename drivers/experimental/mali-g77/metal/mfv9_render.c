/* SPDX-License-Identifier: MIT */
/* What general render passes need beside mfv9_job.c and mfv9_shader.c: pipelines from Metal's functions (mfcs/render_*.inc).
 *
 * Refused, so that the caller draws by other means: more than one layer in a pass, and what mf_pipeline_compile_fs_targets_cb() lists.
 *
 * The functions answer to those of the V3D back end, and parts of them are after it:
 * drivers/v3d71/metal/v3d/mfv3d_shader.c and mfv3d_job.c, by Cosmo for Pectin and cam396 for Malum (both MIT). */
#include "mfv9_private.h"

#include <string.h>

#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"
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
    return mfv9_format(f).ok && mfv9_format(f).tile_format && !mfv9_format(f).bits;
}
/* Smaller levels are read from memory by the shader (tmu_forbidden_mask). */
bool mf_miptree_layout(struct mf_miptree *mt, uint32_t width, uint32_t height, enum mf_format fmt,
                       uint32_t levels) {
    (void)mt, (void)width, (void)height, (void)fmt, (void)levels;
    return false;
}
void mf_surface_init_miptree_level(struct mf_surface *s, struct mf_bo *bo, uint32_t base,
                                   const struct mf_miptree *mt, uint32_t level, enum mf_format fmt) {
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
bool mf_pipeline_borrow_vs(struct mf_device *dev, struct mf_render_pipeline *out,
                           const struct mf_render_pipeline *lender, FILE *log) {
    (void)lender, (void)log;
    mf_pipeline_destroy(dev, out);
    return false;
}
/* There are only passes with one layer here (mf_job_begin_targets_layers), and all is drawn into that one, whatever
 * number the shader writes. The fragment shader, which waits for its vertex shader, reads 0. */
static void forget_layer(nir_shader *s, nir_variable_mode mode) {
    nir_variable *v = nir_find_variable_with_location(s, mode, VARYING_SLOT_LAYER);
    if (!v) return;
    v->data.mode = nir_var_shader_temp;
    nir_fixup_deref_modes(s);
    if (mode == nir_var_shader_in) {
        nir_builder b = nir_builder_at(nir_before_impl(nir_shader_get_entrypoint(s)));
        nir_store_var(&b, v, nir_imm_zero(&b, 1, glsl_get_bit_size(v->type)), 1);
        nir_progress(true, b.impl, nir_metadata_control_flow);
    }
    NIR_PASS(_, s, nir_lower_global_vars_to_local);
    NIR_PASS(_, s, nir_lower_vars_to_ssa);
    NIR_PASS(_, s, nir_opt_dce);
    NIR_PASS(_, s, nir_remove_dead_variables, nir_var_shader_temp | nir_var_function_temp, NULL);
    nir_shader_gather_info(s, nir_shader_get_entrypoint(s));
}
bool mf_pipeline_compile_layered_vertex(struct mf_device *dev, nir_shader *vs, uint8_t gs_prim,
                                        struct mf_render_pipeline *out, FILE *log) {
    (void)gs_prim;
    forget_layer(vs, nir_var_shader_out);
    forget_layer(mfv9_program(&out->fs)->source, nir_var_shader_in);
    return mf_pipeline_compile_vs_with_cs(dev, vs, NULL, out, log);
}

/* ---- jobs ------------------------------------------------------------------------------------------- */
void mf_job_new_part(struct mf_job *job) {
    (void)job; /* every draw brings all of its state */
}
bool mf_job_copy_rt0(struct mf_job *job, const struct mf_surface *dst) {
    (void)job, (void)dst;
    return false;
}
void mf_job_add_bo(struct mf_job *job, struct mf_bo *bo); /* mfv9_job.c */
void mf_job_count_samples(struct mf_job *job, struct mf_bo *bo, uint32_t offset) {
    job->count_bo = bo;
    job->count_offset = offset;
    if (bo) mf_job_add_bo(job, bo);
}
uint64_t mf_count_read(const struct mf_bo *bo, uint32_t offset) {
    const volatile uint64_t *n = (const volatile uint64_t *)((const uint8_t *)bo->map + offset);
    /* This side has cleaned the memory before the job, and its cache may still have the lines from then. */
    for (uint32_t i = 0; i < MF_COUNTER_BYTES; i += 64)
        __asm__ volatile("dc civac, %0" ::"r"((const uint8_t *)n + i));
    __asm__ volatile("dsb sy" ::: "memory");
    uint64_t sum = 0;
    for (uint32_t i = 0; i < MF_COUNTER_BYTES / 8; i++)
        sum += n[i];
    return sum;
}
struct mf_rect mf_job_touched(const struct mf_job *job) {
    struct mf_rect r = {(int)job->bb_x0 & ~15, (int)job->bb_y0 & ~15, ((int)job->bb_x1 + 15) & ~15,
                        ((int)job->bb_y1 + 15) & ~15};
    if (r.x1 > (int)job->width) r.x1 = (int)job->width;
    if (r.y1 > (int)job->height) r.y1 = (int)job->height;
    return r;
}
uint32_t mf_job_draw_new_bos(const struct mf_job *job, const struct mf_draw *d) {
    if (mfv9_heap_full(job, d)) return MF_MAX_JOB_BOS + 1; /* no room, as with too many buffers */
    if (job->draw_count && job->provoking_last != d->provoking_last) return MF_MAX_JOB_BOS + 1; /* one for a job */
    const struct mf_bo *all[128 + MF_MAX_VBS + 2 * MF_MAX_DRAW_TEXTURES];
    uint32_t n = 0, fresh = 0;
    for (uint32_t i = 0; i < (d->ubos ? d->ubo_count : 8) && i < 96; i++)
        all[n++] = d->ubos ? d->ubos[i] : d->ubo_bo[i];
    for (uint32_t i = 0; i < d->num_textures && i < MF_MAX_DRAW_TEXTURES; i++)
        all[n++] = d->textures[i].surface ? d->textures[i].surface->bo : NULL;
    for (uint32_t i = 0; i < d->pipeline->num_vattrs; i++)
        if (d->attr_vb[i] && d->attr_vb[i] < MF_MAX_VBS) all[n++] = d->extra_vbs[d->attr_vb[i] - 1].bo;
    all[n++] = d->vb.bo;
    all[n++] = d->index_bo;
    all[n++] = d->pipeline->vs.bo;
    all[n++] = d->pipeline->fs.bo;
    /* the stacks; and what mf_job_end() adds: three shaders for a tile's beginning and end, and where the averages go */
    uint32_t more = 4;
    for (uint32_t i = 0; job->general && i < job->nrt; i++)
        more += job->rt[i].resolve.bo != NULL;
    /* Far from full: the caller only asks whether they fit, together with its copies of textures. No need to look for each. */
    if (job->bo_count + n + more + 2 * MF_MAX_DRAW_TEXTURES + 8 <= mf_job_bos(job->dev)) return n + more;
    for (uint32_t i = 0; i < n; i++) {
        bool have = !all[i];
        for (uint32_t k = 0; k < i && !have; k++)
            have = all[k] && (all[k] == all[i] || (all[i]->handle && all[k]->handle == all[i]->handle));
        fresh += !have && mfv9_job_find(job, all[i]) < 0;
    }
    return fresh + more;
}
