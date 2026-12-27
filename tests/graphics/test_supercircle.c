#include <assert.h>
#include <math.h>
#include <stdio.h>
#include "../../malum-metal/compositor/supercircle.h"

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
    puts("PASS corner with continuous curvature");
}
