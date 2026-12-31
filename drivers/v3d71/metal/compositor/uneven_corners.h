#pragma once
#include "supercircle.h"

/* Input functions 15 "uec" and 16 "ues" of QuartzCore's shaders: a whole rectangle whose corners have a radius of their own
 * each, round or with continuous curvature. Found from pictures: hundreds of layers with other sizes, radii, borders and
 * places drawn by a Mac's GPU, next to the numbers that come with the draw. For round corners
 * this gives the same to 1 or 2 of 255. Continuous curvature (smooth) is NOT WRITTEN YET: until then such corners are round.
 * u, v run from 0 to 1 over the rectangle. arg[4..11]: the width and height of the corners at u, v = (0, 1), (1, 1),
 * (1, 0) and (0, 0), as parts of the rectangle's. arg[0..3] is only filled in for continuous curvature.
 * Where a border is thicker than half the layer, the sizes for its inner edge are negative, and all is outside.
 * Each corner is the whole shape as if the other three were not there; the smallest coverage of the four counts. */
static inline float rv_uneven_size(float size) {
    return size != 0.0f ? size : 1e-6f;
}
static inline float rv_uneven_field(int smooth, const float *arg, int corner, float u, float v) {
    const float wide = rv_uneven_size(arg[4 + 2 * corner]), high = rv_uneven_size(arg[5 + 2 * corner]);
    const float x = 1.0f - (corner == 1 || corner == 2 ? 1.0f - u : u) / wide;
    const float y = 1.0f - (corner < 2 ? 1.0f - v : v) / high;
    const float ax = x > 0.0f ? x : 0.0f, ay = y > 0.0f ? y : 0.0f;
    (void)smooth;
    return __builtin_sqrtf(ax * ax + ay * ay) - 1.0f;
}

/* Coverage of a pixel. beside: how u and v change to the other pixel of its row in the square of 2 x 2 pixels that Metal's
 * fwidth compares, then to the one of its column. */
static inline float rv_uneven_coverage(int smooth, const float *arg, float u, float v, const float beside[4]) {
    const float across = __builtin_fabsf(beside[0]) + __builtin_fabsf(beside[2]);
    const float down = __builtin_fabsf(beside[1]) + __builtin_fabsf(beside[3]);
    float least = 1.0f;
    for (int k = 0; k < 4; ++k) {
        const float field = rv_uneven_field(smooth, arg, k, u, v);
        /* A round corner's field changes by no more than x and y do: far from the edge there is nothing to compare. */
        const float wide = __builtin_fabsf(rv_uneven_size(arg[4 + 2 * k])), high = __builtin_fabsf(rv_uneven_size(arg[5 + 2 * k]));
        if (!smooth && field < -(across / wide + down / high)) continue;
        const float step =
            __builtin_fabsf(rv_uneven_field(smooth, arg, k, u + beside[0], v + beside[1]) - field) +
            __builtin_fabsf(rv_uneven_field(smooth, arg, k, u + beside[2], v + beside[3]) - field);
        const float c = 0.5f - field / (step > 1e-6f ? step : 1e-6f);
        if (c < least) least = c;
        if (least <= 0.0f) return 0.0f;
    }
    return least;
}
