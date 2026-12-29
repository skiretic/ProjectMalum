#include <assert.h>
#include <math.h>
#include <stdio.h>
#include "../../drivers/v3d71/metal/compositor/supercircle.h"

int main(void) {
    static const float kArgs[][4] = {{0, 0}, {1, 1}, {0.4f, 0.7f}};
    for (int a = 0; a < 3; ++a) {
        const float *arg = kArgs[a];
        /* The curve ends on the sides of the square, the middle is inside and the corner outside. */
        assert(fabsf(rv_supercircle_field(1, 0, arg)) < 1e-5f && fabsf(rv_supercircle_field(0, 1, arg)) < 1e-5f);
        assert(rv_supercircle_field(0, 0, arg) < -0.5f && rv_supercircle_field(1, 1, arg) > 0.1f);
        for (float u = -1; u <= 1; u += 0.125f)
            for (float v = -1; v <= 1; v += 0.125f) {
                const float d = rv_supercircle_field(u, v, arg);
                assert(isfinite(d) && d == rv_supercircle_field(-u, -v, arg));
                if (u >= 0.5f && u < 1) assert(rv_supercircle_field(u + 0.125f, v, arg) >= d - 1e-5f);
            }
        /* A corner of 20 pixels: solid inside, empty outside, soft for about a pixel on the edge. */
        int soft = 0;
        for (int i = 0; i < 30; ++i) {
            const float at = (i + 0.5f) / 20, c = rv_supercircle_coverage(at, at, 0.05f, 0.05f, arg);
            if (i < 12) assert(c == 1);
            if (i > 18) assert(c == 0);
            soft += c > 0 && c < 1;
        }
        assert(soft >= 1 && soft <= 3);
    }
    /* It is flatter than a circle: more of the square is covered on the diagonal. */
    assert(rv_supercircle_field(0.7071068f, 0.7071068f, kArgs[0]) < 0);

    /* The same shape as a field for a rectangle of 200 by 60 with corners of 20. */
    const float shape[2] = {100, 30}, style[3] = {0, 0, 20}, sharp[3] = {0, 0, 0};
    float d[3], e[3];
    rv_supercircle_sdf(100, 0, shape, style, d);
    assert(fabsf(d[0]) < 0.01f && d[1] > 0.999f); /* the middle of a side; the curves of its two corners just meet */
    rv_supercircle_sdf(0, 30, shape, style, d);
    assert(fabsf(d[0]) < 1e-3f && d[1] == 0 && d[2] == 1);
    rv_supercircle_sdf(0, 0, shape, style, d);
    assert(d[0] < -20);
    rv_supercircle_sdf(100, 30, shape, style, d);
    assert(d[0] > 3 && d[0] < 20 && fabsf(d[1] - d[2]) < 1e-3f); /* the corner is cut off */
    rv_supercircle_sdf(100, 30, shape, sharp, e);
    assert(fabsf(e[0]) < 1e-3f); /* without a radius it is not */
    rv_supercircle_sdf(110, 10, shape, sharp, e);
    assert(fabsf(e[0] - 10) < 1e-3f && e[1] == 1);
    for (float x = 0; x < 130; x += 0.5f) { /* no steps on the way out, along the lower side and through the corner */
        rv_supercircle_sdf(x, 25, shape, style, d);
        rv_supercircle_sdf(x + 0.5f, 25, shape, style, e);
        assert(isfinite(d[0]) && e[0] - d[0] > -0.05f && e[0] - d[0] < 1.0f);
        assert(fabsf(d[1] * d[1] + d[2] * d[2] - 1) < 1e-3f);
    }
    puts("PASS corner with continuous curvature");
}
