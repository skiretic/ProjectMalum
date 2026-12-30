/* SPDX-License-Identifier: MIT */
/* Kernels of the Mali v9 back end: mf_compute_* of mfv3d.h, one compute job per dispatch.
 *
 * Textures come as buffers: mfcs lowers every texture access to loads and stores of linear memory when the back end has
 * no texture units for it (tmu_forbidden_mask).
 *
 * Its list of buffers and the way through a dispatch are after the V3D back end's
 * drivers/v3d71/metal/v3d/mfv3d_job.c, by Cosmo for Pectin and cam396 for Malum (both MIT). Sizes of stacks and workgroup memory: after Mesa's src/panfrost (MIT). */
#include "mfv9_private.h"

#include <string.h>

enum {
    /* one dispatch's memory */
    JOB = 0,
    STORAGE = 128,
    TABLES = 192,
    FAU = 320,
    UBOS = FAU + 4 * 128 + 64,
    SSBOS = UBOS + 32 * MF_CS_MAX_UBOS,
    BYTES = SSBOS + 32 * MF_CS_MAX_SSBOS,
};
_Static_assert(!(UBOS & 63) && TABLES + 16 * A2M_TABLE_SLOTS <= FAU, "layout");

uint32_t mf_compute_uniform_bytes(const struct mf_compute_pipeline *p) {
    (void)p;
    return BYTES;
}

static uint32_t threads(const struct mf_compute_pipeline *p) {
    return p->local_size[0] * p->local_size[1] * p->local_size[2];
}
static uint32_t power_of_two(uint32_t v) {
    return 1u << g77_log2(v);
}
static uint32_t instances(const struct mf_compute_pipeline *p, uint32_t groups) {
    const uint32_t most = MFV9_CORE_THREADS / threads(p);
    return power_of_two(groups < most ? groups : most ? most : 1);
}
static uint32_t group_bytes(const struct mf_compute_pipeline *p) {
    const uint32_t wls = mfv9_program(&p->cs)->p.wls_size;
    return wls ? power_of_two(wls < 128 ? 128 : wls) : 0;
}
uint32_t mf_compute_shared_bytes(const struct mf_compute_pipeline *p, uint32_t num_wgs) {
    return (group_bytes(p) * instances(p, num_wgs) * MFV9_CORES + 4095) & ~4095u;
}

void mf_compute_destroy(struct mf_device *dev, struct mf_compute_pipeline *p) {
    mf_shader_destroy(dev, &p->cs);
    memset(p, 0, sizeof(*p));
}

static bool add(struct mf_submit_csd *s, const struct mf_bo *bo, bool written) {
    for (uint32_t i = 0; i < s->bo_handle_count; i++)
        if (s->bo_handles[i] == bo->handle) {
            /* two parts of one buffer: maintain all of it */
            if (s->bo_touch[i].va != bo->touch_va || s->bo_touch[i].bytes != bo->touch_bytes)
                s->bo_touch[i] = (struct mf_touch){0, 0};
            if (!bo->no_sync) {
                s->bo_pre_nosync_mask &= ~(1ull << i);
                if (written && !bo->no_post_sync) s->bo_post_nosync_mask &= ~(1ull << i);
            }
            return true;
        }
    const uint32_t i = s->bo_handle_count;
    if (i >= MF_JOB_BOS) return false;
    s->bo_handles[i] = bo->handle;
    s->bo_touch[i] = (struct mf_touch){bo->touch_va, bo->touch_bytes};
    s->bo_bytes[i] = bo->size != ~0u ? bo->size : 0;
    if (bo->no_sync) s->bo_pre_nosync_mask |= 1ull << i;
    if (bo->no_sync || !written || bo->no_post_sync) s->bo_post_nosync_mask |= 1ull << i;
    s->bo_handle_count++;
    return true;
}

static uint32_t buffer_bytes(const struct mf_bo *bo, uint32_t offset, uint32_t bytes) {
    return bytes ? bytes : bo->size > offset ? bo->size - offset : 0;
}

bool mf_compute_run(struct mf_device *dev, const struct mf_compute_dispatch *d) {
    if (!dev || !d || !d->pipeline || !d->pipeline->cs.bo || d->num_textures) return false;
    if (!d->wg_x || !d->wg_y || !d->wg_z) return true;
    const struct mf_compute_pipeline *p = d->pipeline;
    const struct mfv9_program *g = mfv9_program(&p->cs);
    struct mf_bo *bo = d->unif_bo;
    if (!bo && mfv9_grown(dev, &dev->csd_unif_bo, BYTES, "kernel arguments", true)) bo = dev->csd_unif_bo;
    if (!bo || !bo->map || bo->size < BYTES) return false;
    uint8_t *m = bo->map;
    const uint32_t va = bo->offset;
    memset(m, 0, BYTES);

    struct mf_submit_csd sub = {0};
    bool ok = add(&sub, p->cs.bo, false) && add(&sub, bo, false);

    const uint32_t each = group_bytes(p);
    if (each) {
        const uint64_t groups = (uint64_t)d->wg_x * d->wg_y * d->wg_z;
        const uint32_t n = groups < MFV9_CORE_THREADS ? (uint32_t)groups : MFV9_CORE_THREADS;
        const uint32_t bytes = mf_compute_shared_bytes(p, n);
        if (!mfv9_grown(dev, &dev->csd_shared_bo, bytes, "threadgroup memory", false)) return false;
        g77_workgroup_memory((uint32_t *)(m + STORAGE), each, instances(p, n), dev->csd_shared_bo->offset);
        ok = ok && add(&sub, dev->csd_shared_bo, false);
    } else {
        g77_no_local_storage((uint32_t *)(m + STORAGE));
    }
    if (g->p.tls_size) {
        const struct mf_bo *stack = mfv9_stack(dev, g->p.tls_size, (uint32_t *)(m + STORAGE));
        ok = ok && stack && add(&sub, stack, false);
    }

    for (uint32_t i = 0; i < MF_CS_MAX_UBOS; i++) {
        if (!d->ubo_bo[i]) continue;
        g77_buffer((uint32_t *)(m + UBOS + 32 * i), d->ubo_bo[i]->offset + d->ubo_offset[i],
                   buffer_bytes(d->ubo_bo[i], d->ubo_offset[i], d->ubo_size[i]));
        ok = ok && add(&sub, d->ubo_bo[i], false);
    }
    for (uint32_t i = 0; i < MF_CS_MAX_SSBOS; i++) {
        if (!d->ssbo_bo[i]) continue;
        g77_buffer((uint32_t *)(m + SSBOS + 32 * i), d->ssbo_bo[i]->offset + d->ssbo_offset[i],
                   buffer_bytes(d->ssbo_bo[i], d->ssbo_offset[i], d->ssbo_size[i]));
        ok = ok && add(&sub, d->ssbo_bo[i], i >= 64 || !(d->ssbo_readonly_mask >> i & 1));
    }
    if (!ok) return false;
    g77_resource((uint32_t *)(m + TABLES + 16 * A2M_TABLE_BUFFER), va + UBOS, 32 * MF_CS_MAX_UBOS);
    g77_resource((uint32_t *)(m + TABLES + 16 * A2M_TABLE_STORAGE), va + SSBOS, 32 * MF_CS_MAX_SSBOS);

    uint32_t *fau = (uint32_t *)(m + FAU);
    memcpy(fau, g->p.fau, 4 * g->p.fau_words);
    const uint32_t system[9] = {d->all_x ? d->all_x : d->wg_x,
                                d->all_y ? d->all_y : d->wg_y,
                                d->all_z ? d->all_z : d->wg_z,
                                d->base_x,
                                d->base_y,
                                d->base_z,
                                p->local_size[0],
                                p->local_size[1],
                                p->local_size[2]};
    memcpy(fau, system, 4 * (g->p.sysval_words < 9 ? g->p.sysval_words : 9));

    uint32_t *job = (uint32_t *)(m + JOB);
    g77_job_header(job, G77_JOB_COMPUTE, 1, 0, 0, 0, 0);
    g77_compute(job, p->local_size, (unsigned[]){d->wg_x, d->wg_y, d->wg_z}, 0,
                &(struct g77_shader_env){.resources = (va + TABLES) | A2M_TABLE_SLOTS,
                                         .shader = g->program_va,
                                         .thread_storage = va + STORAGE,
                                         .fau = va + FAU,
                                         .fau_count = (g->p.fau_words + 1) / 2});
    sub.cfg[0] = va + JOB;
    if (d->not_first || d->not_last)
        for (uint32_t i = 2; i < sub.bo_handle_count;
             i++) { /* the slices around this one do the maintenance */
            if (d->not_first) sub.bo_pre_nosync_mask |= 1ull << i;
            if (d->not_last) sub.bo_post_nosync_mask |= 1ull << i;
        }
    return dev->ops->submit_csd(dev->backend, &sub);
}
