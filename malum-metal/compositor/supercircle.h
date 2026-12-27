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

/* Coverage of a pixel; pu and pv are the steps of u and v from one pixel to the next. */
static inline float rv_supercircle_coverage(float u, float v, float pu, float pv, const float *arg) {
    const float r = __builtin_sqrtf(u * u + v * v);
    float step = r > 0.0f ? (__builtin_fabsf(u) * pu + __builtin_fabsf(v) * pv) / r : pu;
    if (step < 1e-4f) step = 1e-4f;
    const float c = 0.5f - rv_supercircle_field(u, v, arg) / step;
    return c < 0.0f ? 0.0f : (c > 1.0f ? 1.0f : c);
}
