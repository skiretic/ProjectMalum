#pragma once
#include <stddef.h>
#include <stdint.h>
#include "fragment_blend.h"
#include "image_inputs.h"

/* Whether the built-in renderer (_rvDraw, RV_FS_GENERIC) knows this combination: the texture function, the blend
 * function and the inputs of the active images. */
static inline int fragment_built_in(const uint8_t *config) {
    const unsigned function = config[33], blend = config[34], images = config[36];
    if (blend > 11 && blend != 0x3f && fragment_blend_code(blend) == RV_BF_NONE) return 0;
    if (images == 0) return function == 0 || function == 13;
    if (function == 0) return 1; /* the vertex colour; no image is read */
    if (images > 2) return 0;
    for (unsigned i = 0; i < images; ++i) {
        const unsigned coordinates = config[16 * i + 1];
        if (rv_input_for_function(config[16 * i]) == RV_IN_NONE) return 0;
        if (coordinates != RV_COORD_NONE && coordinates != RV_COORD_CLAMP) return 0;
    }
    switch (function) {
    case 1:
    case 3:
    case 11:
    case 12:
    case 18:
    case 19:
    case 20:
    case 22:
    case 53:
    case 57:
    case 60:
    case 68:
    case 91:
    case 103:
    case 104:
        return images == 1;
    case 5:
    case 6:
    case 7:
    case 10:
    case 14:
    case 15:
    case 52:
        return images == 2;
    case 56:
        return 1;
    }
    return 0;
}

/* FragmentShaderConfig at fragment buffer 0 has two 16-byte image records.
 * Only active records count. The other slot may still describe a previous draw.
 * QuartzCore draws with the generic shader until the specialized one is compiled, and what does not change is not
 * drawn again: a combination left out here stays missing on the screen. */
static inline int fragment_requires_air(const uint8_t *config, size_t length) {
    if (!config || length < 40) return 0;
    for (unsigned i = 0; i < config[36] && i < 2; ++i) {
        switch (config[16 * i]) {
        case 11: /* continuous corner coverage */
        case 15: /* a corner radius for each corner */
        case 16: /* the same with continuous curvature */
        case 18: /* distance field */
        case 21: /* distance and normal */
        case 22: /* the same with a corner radius for each corner */
            return 1;
        }
    }
    return !fragment_built_in(config);
}
