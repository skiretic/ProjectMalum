/* SPDX-License-Identifier: MIT */
/* Vertex functions whose AIR came out wrong for the Mali: translated, then checked by NIR's own validation, which the plug-in is
 * built without. air_test FILE.bc FUNCTION ... */
#include "air2nir.h"
#include "compiler/nir/nir.h"
#include "mfv3d_offline.h"
#include <stdio.h>
#include <stdlib.h>

int main(int argc, char **argv) {
    struct mf_offline backend;
    struct mf_device dev;
    mf_offline_init(&backend);
    if (!mf_device_init(&dev, &mf_offline_ops, &backend)) return 1;
    for (int i = 1; i + 1 < argc; i += 2) {
        FILE *f = fopen(argv[i], "rb");
        static char bc[1 << 20];
        const size_t n = f ? fread(bc, 1, sizeof(bc), f) : 0;
        if (f) fclose(f);
        struct mf_air_varyings v = {0};
        struct mf_air_info info;
        char err[256] = "";
        nir_shader *s = mf_air_to_nir(&dev, bc, n, argv[i + 1], NULL, &v, &info, err, sizeof(err));
        if (!s) {
            printf("%s: %s\n", argv[i + 1], err);
            return 1;
        }
        nir_validate_shader(s, "after the translation"); /* aborts */
        printf("%s: translated and valid\n", argv[i + 1]);
    }
    return 0;
}
