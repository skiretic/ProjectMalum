#pragma once
#include "supercircle.h"

/* Input functions 15 "uec", 16 "ues" and 22 "usd" of QuartzCore's shaders: a whole rectangle whose corners have a radius of their own
 * each, round or with continuous curvature. Found from pictures: hundreds of layers with other sizes, radii, borders and
 * places drawn by a Mac's GPU, next to the numbers that come with the draw. For round corners
 * this gives the same to 1 or 2 of 255. Continuous curvature (smooth) is that of supercircle.h, found in the same way.
 * u, v run from 0 to 1 over the rectangle. arg[4..11]: the width and height of the corners at u, v = (0, 1), (1, 1),
 * (1, 0) and (0, 0), as parts of the rectangle's; for continuous curvature the whole curve's, 1.528665 radii. There arg[0..3]
 * says how much of a circle the curves have that run to the sides v = 1, u = 1, v = 0 and u = 0: 0 until two corners meet.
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
    if (smooth) {
        const float part[2] = {arg[corner < 2 ? 0 : 2], arg[corner == 1 || corner == 2 ? 1 : 3]};
        return rv_supercircle_field(ax, ay, part);
    }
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

/* RV_IN_USD: the distance field of such a rectangle, given back as by rv_supercircle_sdf. u, v: from the middle. arg[0..7] as
 * there; arg[8..11]: the radii of the corners in the order above (v > 0 is the side v = 1), negative for continuous curvature.
 * How much of a circle is in a continuous corner follows from both radii on a side and its length. As with the coverage, each
 * corner is a shape of its own, the two sides that meet there, and the one that a place is farthest out of counts. */
static __attribute__((noinline, unused)) void rv_uneven_sdf(float u, float v, const float *arg, float out[4]) {
    float nx = 0.0f, ny = 1.0f;
    out[0] = -1e30f;
    for (int k = 0; k < 4; ++k) {
        const int right = k == 1 || k == 2, below = k < 2;
        const float x = (right ? u : -u) - arg[0], y = (below ? v : -v) - arg[1]; /* from the two sides, below 0 inside */
        const float radius = __builtin_fabsf(arg[8 + k]), reach = radius * RV_CORNER_REACH;
        float part[2] = {1.0f, 1.0f}, toward[2], far;
        if (arg[8 + k] < 0.0f)
            for (int side = 0; side < 2; ++side) { /* the next corner to the left or right, then the one above or below */
                const float both = radius + __builtin_fabsf(arg[8 + (side ? 3 - k : k ^ 1)]);
                const float p = (both * RV_CORNER_REACH - 2.0f * arg[side]) / (both * (RV_CORNER_REACH - 1.0f));
                part[side] = p > 0.0f ? p < 1.0f ? p : 1.0f : 0.0f;
            }
        const float high = x > y ? x : y, low = x > y ? y : x;
        if (low <= -reach && (high >= -radius || part[0] + part[1] == 0.0f || part[0] * part[1] == 1.0f)) { /* only its sides */
            far = high, toward[0] = x > y ? 1.0f : 0.0f, toward[1] = x > y ? 0.0f : 1.0f;
        } else {
            const float unit = 1.0f / (reach > 1e-6f ? reach : 1e-6f);
            far = rv_corner_distance(x * unit + 1.0f, y * unit + 1.0f, part, toward) * reach;
        }
        if (far > out[0]) out[0] = far, nx = right ? toward[0] : -toward[0], ny = below ? toward[1] : -toward[1];
    }
    rv_corner_direction(u, v, arg, nx, ny, out);
}
