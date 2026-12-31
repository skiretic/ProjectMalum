#pragma once

/* A corner with continuous curvature (CALayer.cornerCurve). Found from pictures that a Mac's GPU drew
 * of layers of chosen size and radius in half floats (tests/g77/corner_shape.m), and from the bytes that come with the draws.
 * u, v: the place of a pixel's middle. 1 is the layer's side, 0 is 1.528665 corner radii inside of it, as far as the curve goes.
 * In the half of the corner that is nearer to the upper or lower side, the edge is at
 *     sqrt(u * u + v * v) = 1 / rv_corner_bulge(|u| / |v|),
 * and in the other half the same with u and v exchanged. A layer that is too small for the whole curve has more and more of a
 * quarter of a circle in it: arg[0] says how much where the curve runs to the upper or lower side, arg[1] where it runs to the
 * left or right one, from 0 (none) to 1 (only the circle). arg[2] and arg[3] repeat that for the opposite sides.
 * The numbers were always in pairs there, so only the first two are read. mfws.c has the same functions for the GPU. */
/* Of the curve along a side, in corner radii. Passed: for a radius of 40 the inner vertex is 61.1466 from the sides, for 20 it is
 * 30.5733, for 55 the step of u is 1/84.077. */
#define RV_CORNER_REACH 1.528665f
/* The circle: with arg 1 the edge is this circle to 1e-7 at 24 places */
#define RV_CORNER_MIDDLE (1.0f - 1.0f / RV_CORNER_REACH)  /* of the circle, in u and v */
#define RV_CORNER_ROUND (1.0f / RV_CORNER_REACH)          /* the circle's radius */
/* An edge is never sharper than that: for a radius of 20000 the coverage changes by 0.327 from pixel to pixel, 1 / (20000 * reach)
 * is 0.327 of 1e-4 */
#define RV_CORNER_LEAST_STEP 1e-4f
/* rv_corner_bulge's factors of t^2 to t^6, by least squares over 60 places on the edge for a radius of 100000, each known to 5e-8.
 * Left over: 1.3e-7 at most, 0.0001 pixels for a radius of 500. Degree 5 leaves 4.9e-4, degree 7 nothing less than 6. */
#define RV_CORNER_2 -0.268537f
#define RV_CORNER_3 -1.268003f
#define RV_CORNER_4 3.641173f
#define RV_CORNER_5 -3.155974f
#define RV_CORNER_6 0.926044f

/* One over the edge's distance from u, v = 0, minus 1. t: the smaller coordinate divided by the larger one */
static inline float rv_corner_bulge(float t) {
    return t * t * (RV_CORNER_2 + t * (RV_CORNER_3 + t * (RV_CORNER_4 + t * (RV_CORNER_5 + t * RV_CORNER_6))));
}

/* Field and its change with the smaller (slope[0]) and the larger coordinate (slope[1]); low <= high, both at least 0 */
static inline float rv_corner_slopes(float low, float high, float part, float slope[2]) {
    const float far = __builtin_sqrtf(low * low + high * high);
    if (!(far > 0.0f)) {
        slope[0] = 0.0f, slope[1] = 1.0f;
        return -1.0f;
    }
    const float over = 1.0f / high, t = low * over, edge = 1.0f / (1.0f + rv_corner_bulge(t));
    /* the change of 1 / (1 + bulge) with t, with the sign turned */
    const float turn = t * (2 * RV_CORNER_2 + t * (3 * RV_CORNER_3 + t * (4 * RV_CORNER_4 + t * (5 * RV_CORNER_5 + t * 6 * RV_CORNER_6)))) *
                       edge * edge * over;
    float field = far - edge;
    slope[0] = low / far + turn, slope[1] = high / far - t * turn;
    if (part > 0.0f) {
        const float a = low > RV_CORNER_MIDDLE ? low - RV_CORNER_MIDDLE : 0.0f, b = high > RV_CORNER_MIDDLE ? high - RV_CORNER_MIDDLE : 0.0f;
        const float r = __builtin_sqrtf(a * a + b * b), one = r > 0.0f ? 1.0f / r : 0.0f;
        field += (r - RV_CORNER_ROUND - field) * part;
        slope[0] += (a * one - slope[0]) * part, slope[1] += (b * one - slope[1]) * part;
    }
    return field;
}

/* RV_IN_SUP, RV_IN_SCF. Below 0 inside the shape, 0 on its edge, above 0 outside. */
static inline float rv_supercircle_field(float u, float v, const float *arg) {
    const float x = __builtin_fabsf(u), y = __builtin_fabsf(v), low = x < y ? x : y, high = x < y ? y : x;
    const float part = x < y ? arg[0] : arg[1];
    float field = __builtin_sqrtf(x * x + y * y) - 1.0f / (1.0f + rv_corner_bulge(high > 0.0f ? low / high : 0.0f));
    if (part > 0.0f) {
        const float a = low > RV_CORNER_MIDDLE ? low - RV_CORNER_MIDDLE : 0.0f, b = high > RV_CORNER_MIDDLE ? high - RV_CORNER_MIDDLE : 0.0f;
        field += (__builtin_sqrtf(a * a + b * b) - RV_CORNER_ROUND - field) * part;
    }
    return field;
}

/* Is a pixel far enough inside to be covered as a whole? The edge is nowhere nearer than 1. How fast the field changes depends on the
 * place: worked out from the formula, by at most 1.05 times what u and v do beyond 1, 1.08 from 0.8 on, 1.28 at 0.4, and without
 * limit towards the middle, where the edge is far away. So 0.53 isn't a bound for each place; it was tried: with the change to the
 * pixels beside, this never said so of a pixel that is covered less (a million places, 25 pairs of arg, 9 steps from .001 to 1). */
static inline int rv_corner_inside(float u, float v, float steps) {
    const float room = 1.0f - 0.53f * steps - 0.5f * RV_CORNER_LEAST_STEP;
    return room > 0.0f && u * u + v * v < room * room;
}
static inline float rv_corner_edge(float field, float step) {
    const float c = 0.5f - field / (step > RV_CORNER_LEAST_STEP ? step : RV_CORNER_LEAST_STEP);
    return c > 0.0f ? c < 1.0f ? c : 1.0f : 0.0f;
}

/* How much of a pixel is covered, 0 to 1. pu, pv: the change of u and v from one pixel to the next. */
static inline float rv_supercircle_coverage(float u, float v, float pu, float pv, const float *arg) {
    if (rv_corner_inside(u, v, pu + pv)) return 1.0f;
    const float x = __builtin_fabsf(u), y = __builtin_fabsf(v);
    float slope[2];
    const int upper = x < y;
    const float field = upper ? rv_corner_slopes(x, y, arg[0], slope) : rv_corner_slopes(y, x, arg[1], slope);
    return rv_corner_edge(field, __builtin_fabsf(slope[0]) * (upper ? pu : pv) + __builtin_fabsf(slope[1]) * (upper ? pv : pu));
}

/* Distance from the edge near one corner, in the units of x and y, and its direction there. x, y: 1 on the two sides, 0 one
 * reach inside of them, and on from there. part: how much of a circle there is, as arg[0], arg[1] above. */
static inline __attribute__((always_inline)) float rv_corner_distance(float x, float y, const float part[2], float toward[2]) {
    const int wide = x > y;
    const float px = x > 0.0f ? x : 0.0f, py = y > 0.0f ? y : 0.0f, high = wide ? x : y;
    const float middle = RV_CORNER_MIDDLE * (part[0] > part[1] ? part[0] : part[1]);
    float field;
    if (high > 0.0f) {
        const float far = __builtin_sqrtf(px * px + py * py), t = (wide ? py : px) / high;
        /* Between the two halves there is some of the other one's circle too, half and half on the diagonal: 0.4975 and 0.5000
         * were measured there, 0.0435 at t = 0.536, 0 below 0.5 (40 places across the diagonal) */
        const float own = part[wide], other = part[!wide], some = t > 0.5f ? own + (other - own) * (t - 0.5f) : own;
        field = far - 1.0f / (1.0f + rv_corner_bulge(t) * (far < 1.0f ? far : 1.0f));
        if (some > 0.0f) {
            const float a = px > RV_CORNER_MIDDLE ? px - RV_CORNER_MIDDLE : 0.0f, b = py > RV_CORNER_MIDDLE ? py - RV_CORNER_MIDDLE : 0.0f;
            field += (__builtin_sqrtf(a * a + b * b) - RV_CORNER_ROUND - field) * some;
        }
    } else /* neither curve reaches here */
        field = -1.0f + (1.0f - RV_CORNER_ROUND) * part[wide];
    if (high < middle) field += high - middle;

    const float nx = x > middle ? x - middle : 0.0f, ny = y > middle ? y - middle : 0.0f;
    if (nx > 0.0f || ny > 0.0f) {
        const float one = 1.0f / __builtin_sqrtf(nx * nx + ny * ny);
        toward[0] = nx * one, toward[1] = ny * one;
    } else
        toward[0] = wide ? 1.0f : 0.0f, toward[1] = wide ? 0.0f : 1.0f;
    return field;
}
/* What a distance field gives back: some of the direction from the middle (arg[3]), and turned by a matrix (arg[4..7]) */
static inline __attribute__((always_inline)) void rv_corner_direction(float u, float v, const float *arg, float nx, float ny, float out[4]) {
    if (arg[3] != 0.0f) {
        const float my = arg[1] != 0.0f ? arg[0] * v / arg[1] : v, far = __builtin_sqrtf(u * u + my * my), one = far > 0.0f ? 1.0f / far : 1.0f;
        nx += (u * one - nx) * arg[3], ny += (my * one - ny) * arg[3];
        const float l = nx * nx + ny * ny, norm = l > 0.0f ? 1.0f / __builtin_sqrtf(l) : 1.0f;
        nx *= norm, ny *= norm;
    }
    out[1] = arg[4] * nx + arg[5] * ny;
    out[2] = arg[6] * nx + arg[7] * ny;
    out[3] = 1.0f;
}

/* RV_IN_SCD: a whole rectangle with such corners. out: the distance from its edge in the units of u, negative inside; the
 * direction in x and y; 1. u, v: from the rectangle's middle. arg[0], arg[1]: half its width and height. arg[3]: how much of the
 * direction comes from the middle instead of the edge; arg[4..7]: a matrix for it. arg[8], arg[9]: how much of a circle there is
 * in the corners, as arg[0], arg[1] above. arg[10]: the corner radius. A rectangle with round corners has a 1 in both. */
static inline void rv_supercircle_sdf(float u, float v, const float *arg, float out[4]) {
    const float reach = arg[10] * RV_CORNER_REACH, unit = 1.0f / (reach > 1e-6f ? reach : 1e-6f);
    float toward[2];
    out[0] = rv_corner_distance((__builtin_fabsf(u) - arg[0]) * unit + 1.0f, (__builtin_fabsf(v) - arg[1]) * unit + 1.0f, arg + 8, toward) * reach;
    rv_corner_direction(u, v, arg, u < 0.0f ? -toward[0] : toward[0], v < 0.0f ? -toward[1] : toward[1], out);
}
