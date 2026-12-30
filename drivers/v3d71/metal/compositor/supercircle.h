#pragma once

/* Input functions 11 "sup" and 18 "scf" of QuartzCore's shaders: a rounded corner whose curvature starts gently
 * (CALayer.cornerCurve continuous). u, v run from -1 to 1 over the corner's square; image_arg[0].xy says for each
 * side how short its straight part is: 0 the full curve, 1 almost a circle.
 * Returns the distance from the edge, negative inside. */
static inline float rv_supercircle_field(float u, float v, const float *arg) {
    const float x = __builtin_fabsf(u), y = __builtin_fabsf(v);
    const float big = x > y ? x : y, t = big == 0.0f ? 0.0f : (x < y ? x : y) / big;
    const float bulge =
        t * t * ((((3.15601f - 0.926054f * t) * t - 3.64122f) * t + 1.26803f) * t + 0.268531f);
    const float full = __builtin_sqrtf(x * x + y * y) + 1.0f - 1.0f / (1.0f - bulge);
    float cx = 1.528665f * x - 0.528665f, cy = 1.528665f * y - 0.528665f;
    if (cx < 0.0f) cx = 0.0f;
    if (cy < 0.0f) cy = 0.0f;
    const float circle = 0.6541656f * __builtin_sqrtf(cx * cx + cy * cy) + 0.3458344f;
    const float k = y > x ? arg[0] : arg[1];
    return full + (circle - full) * k - 1.0f;
}

/* Coverage of a pixel; pu and pv are the steps of u and v from one pixel to the next. The edge is as wide as the field
 * changes from pixel to pixel in x and in y, added (Metal's fwidth). */
static inline float rv_supercircle_coverage(float u, float v, float pu, float pv, const float *arg) {
    const float field = rv_supercircle_field(u, v, arg);
    float step = __builtin_fabsf(rv_supercircle_field(u + pu, v, arg) - field) +
                 __builtin_fabsf(rv_supercircle_field(u, v + pv, arg) - field);
    if (step < 1e-4f) step = 1e-4f;
    const float c = 0.5f - field / step;
    return c < 0.0f ? 0.0f : (c > 1.0f ? 1.0f : c);
}

/* supercircle_sdf_image, function 21 "scd": the same shape as a distance field for a whole rectangle. x, y: from its
 * middle, not negative. shape: half width, half height. style: straightness for x and y, and the corner's radius.
 * out: distance in the units of x (negative inside) and the direction outwards. */
static inline void rv_supercircle_sdf(float x, float y, const float *shape, const float *style,
                                      float out[3]) {
    const float kx = style[0], ky = style[1], radius = __builtin_fabsf(style[2]);
    const float corner = 1.528665f * radius; /* the length of the side that the curve takes */
    const float round = corner + (radius - corner) * (kx > ky ? kx : ky);
    const float nx = x - shape[0] + round, ny = y - shape[1] + round;
    const float inside = nx > ny ? nx : ny;
    out[0] = inside < 0.0f ? inside : 0.0f;
    if (corner > 0.0f) {
        float u = (x - shape[0] + corner) / corner, v = (y - shape[1] + corner) / corner;
        if (u < 0.0f) u = 0.0f;
        if (v < 0.0f) v = 0.0f;
        const float big = u > v ? u : v, t = big == 0.0f ? 0.0f : (u < v ? u : v) / big;
        const float length = __builtin_sqrtf(u * u + v * v);
        const float bulge = t * t * (length < 1.0f ? length : 1.0f) *
                            ((((3.15601f - 0.926054f * t) * t - 3.64122f) * t + 1.26803f) * t + 0.268531f);
        const float full = length + 1.0f - 1.0f / (1.0f - bulge);
        float cx = 1.528665f * u - 0.528665f, cy = 1.528665f * v - 0.528665f;
        if (cx < 0.0f) cx = 0.0f;
        if (cy < 0.0f) cy = 0.0f;
        const float circle = 0.6541656f * __builtin_sqrtf(cx * cx + cy * cy) + 0.3458344f;
        const float side = v > u ? 1.0f : -1.0f;
        float w = 0.5f - side + side * t; /* near the diagonal both sides count */
        w = w < 0.0f ? 0.0f : (w > 1.0f ? 1.0f : w);
        const float k = kx + (ky - kx) * w;
        out[0] += corner * (full + (circle - full) * k - 1.0f);
    } else if (inside > 0.0f) {
        out[0] = inside;
    }
    const float mx = nx > 0.0f ? nx : 0.0f, my = ny > 0.0f ? ny : 0.0f;
    const float length = __builtin_sqrtf(mx * mx + my * my);
    out[1] = length > 0.0f ? mx / length : (nx > ny ? 1.0f : 0.0f);
    out[2] = length > 0.0f ? my / length : (nx > ny ? 0.0f : 1.0f);
}
