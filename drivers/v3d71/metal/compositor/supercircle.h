#pragma once

/* A corner with continuous curvature (CALayer.cornerCurve). NOT WRITTEN YET: until then the corner is square.
 * arg: the image's twelve floats as Core Animation passes them (RvRaster.stArg, st[] in mfws.c). u, v: the coordinates at the
 * middle of a pixel. mfws.c has the same functions for the GPU. */

/* RV_IN_SUP, RV_IN_SCF. Below 0 inside the shape, 0 on its edge, above 0 outside. */
static inline float rv_supercircle_field(float u, float v, const float *arg) {
    const float x = __builtin_fabsf(u), y = __builtin_fabsf(v);
    (void)arg;
    return (x > y ? x : y) - 1.0f;
}

/* How much of a pixel is covered, 0 to 1. pu, pv: the change of u and v from one pixel to the next. */
static inline float rv_supercircle_coverage(float u, float v, float pu, float pv, const float *arg) {
    (void)pu;
    (void)pv;
    return rv_supercircle_field(u, v, arg) < 0.0f ? 1.0f : 0.0f;
}

/* RV_IN_SCD: a whole rectangle with such corners. out: the distance from its edge in the units of u, negative inside; the
 * direction in x and y; 1. That is what rv_sdf_image gives for RV_IN_RSD, a rectangle without corners. */
static inline void rv_supercircle_sdf(float u, float v, const float *arg, float out[4]) {
    const float x = __builtin_fabsf(u) - arg[0], y = __builtin_fabsf(v) - arg[1];
    out[0] = x > y ? x : y;
    out[1] = x > y ? (u < 0.0f ? -1.0f : 1.0f) : 0.0f;
    out[2] = x > y ? 0.0f : (v < 0.0f ? -1.0f : 1.0f);
    out[3] = 1.0f;
}
