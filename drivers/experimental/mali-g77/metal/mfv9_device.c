/* SPDX-License-Identifier: MIT */
/* The device of the Mali v9 back end. Buffers, statistics and the kernel interface are the renderer's own
 * (mfv3d_device.c, mfv3d_iokit.c); mfv3d_device.c is built with its two V3D functions renamed.
 * What is here in their place is after drivers/v3d71/metal/v3d/mfv3d_device.c,
 * by Cosmo for Pectin and cam396 for Malum (both MIT). */
#include "mfv9_private.h"

#include "mfv3d_iokit.h"

#include <pthread.h>
#include <string.h>

#include "compiler/glsl_types.h"

bool mf_device_init(struct mf_device *dev, const struct mf_backend_ops *ops, void *backend) {
    *dev = (struct mf_device){.ops = ops, .backend = backend};
    glsl_type_singleton_init_or_ref();
    if (ops == &mf_iokit_ops) {
        mfv9_keep_nir = ((struct mf_iokit *)backend)->info.hub_ident1 == MALUM_G77_SIMULATED;
        dev->job_bos = mf_iokit_job_bos(backend);
    }
    return true;
}
/* Only the V3D compiler tries several strategies for a large shader. */
void mf_device_set_strategy_threads(struct mf_device *dev, unsigned n) {
    (void)dev, (void)n;
}
bool mfv9_grown(struct mf_device *dev, struct mf_bo **bo, uint32_t bytes, const char *name, bool map) {
    if (*bo && (*bo)->size >= bytes) return true;
    struct mf_bo *b = mf_bo_create_ex(dev, bytes, name, map);
    if (!b) return false;
    if (*bo) mf_bo_destroy(dev, *bo);
    *bo = b;
    return true;
}
struct mf_bo *mfv9_stack(struct mf_device *dev, uint32_t bytes, uint32_t *storage) {
    /* One for each size, kept until the end: draws that are not submitted yet have the address of theirs already. */
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    const uint32_t each = 1u << g77_log2(bytes < 16 ? 16 : bytes), i = g77_log2(each) - 4;
    if (i >= sizeof(dev->stacks) / sizeof(dev->stacks[0])) return NULL;
    pthread_mutex_lock(&lock);
    const bool ok =
        mfv9_grown(dev, &dev->stacks[i], each * MFV9_CORE_THREADS * MFV9_CORES, "thread stacks", false);
    pthread_mutex_unlock(&lock);
    if (!ok) return NULL;
    g77_stack(storage, each, dev->stacks[i]->offset);
    return dev->stacks[i];
}
void mf_device_finish(struct mf_device *dev) {
    for (unsigned i = 0; i < sizeof(dev->stacks) / sizeof(dev->stacks[0]); i++)
        if (dev->stacks[i]) mf_bo_destroy(dev, dev->stacks[i]);
    if (dev->csd_shared_bo) mf_bo_destroy(dev, dev->csd_shared_bo);
    if (dev->csd_unif_bo) mf_bo_destroy(dev, dev->csd_unif_bo);
    mf_shader_cache_free(dev);
    glsl_type_singleton_decref();
    memset(dev, 0, sizeof(*dev));
}
