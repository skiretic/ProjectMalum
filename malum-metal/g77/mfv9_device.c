/* The device of the Mali v9 back end. Buffers, statistics and the kernel interface are the renderer's own
 * (mfv3d_device.c, mfv3d_iokit.c); mfv3d_device.c is built with its two V3D functions renamed. */
#include "mfv9_private.h"

#include "mfv3d_iokit.h"

#include <string.h>

#include "compiler/glsl_types.h"

bool mf_device_init(struct mf_device *dev, const struct mf_backend_ops *ops, void *backend) {
    *dev = (struct mf_device){.ops = ops, .backend = backend};
    glsl_type_singleton_init_or_ref();
    if (ops == &mf_iokit_ops) mfv9_keep_nir = ((struct mf_iokit *)backend)->info.hub_ident1 == MALUM_G77_SIMULATED;
    return true;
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
    const uint32_t each = 1u << g77_log2(bytes < 16 ? 16 : bytes);
    if (!mfv9_grown(dev, &dev->stack_bo, each * MFV9_CORE_THREADS * MFV9_CORES, "thread stacks", false)) return NULL;
    g77_stack(storage, each, dev->stack_bo->offset);
    return dev->stack_bo;
}
void mf_device_finish(struct mf_device *dev) {
    if (dev->stack_bo) mf_bo_destroy(dev, dev->stack_bo);
    if (dev->csd_shared_bo) mf_bo_destroy(dev, dev->csd_shared_bo);
    if (dev->csd_unif_bo) mf_bo_destroy(dev, dev->csd_unif_bo);
    glsl_type_singleton_decref();
    memset(dev, 0, sizeof(*dev));
}
/* No program cache on disk yet: every process compiles what it uses. */
bool mf_device_use_user_cache(struct mf_device *dev) {
    (void)dev;
    return false;
}
bool mf_device_set_shader_cache_dir(struct mf_device *dev, const char *dir) {
    (void)dev, (void)dir;
    return true;
}
void mf_shader_cache_free(struct mf_device *dev) {
    (void)dev;
}
