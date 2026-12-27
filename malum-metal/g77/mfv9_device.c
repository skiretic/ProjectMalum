/* The device of the Mali v9 back end. Buffers, statistics and the kernel interface are the renderer's own
 * (mfv3d_device.c, mfv3d_iokit.c); mfv3d_device.c is built with its two V3D functions renamed. */
#include "mfv9_private.h"

#include <string.h>

#include "compiler/glsl_types.h"

bool mf_device_init(struct mf_device *dev, const struct mf_backend_ops *ops, void *backend) {
    *dev = (struct mf_device){.ops = ops, .backend = backend};
    glsl_type_singleton_init_or_ref();
    return true;
}
void mf_device_finish(struct mf_device *dev) {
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
