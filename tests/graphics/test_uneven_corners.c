#include <assert.h>
#include <math.h>
#include <stdio.h>
#include "../../drivers/v3d71/metal/compositor/uneven_corners.h"

enum { WIDE = 200, HIGH = 160 };
static float pixel(int smooth, const float *arg, int x, int y) { /* the rectangle begins at an even pixel */
    const float beside[4] = {(x & 1 ? -1.0f : 1.0f) / WIDE, 0, 0, (y & 1 ? -1.0f : 1.0f) / HIGH};
    return rv_uneven_coverage(smooth, arg, (x + 0.5f) / WIDE, (y + 0.5f) / HIGH, beside);
}

int main(void) {
    /* Pixels at the edge of three layers of 200 x 160, two at each corner, as a Mac's GPU covers them */
    static const struct {
        int smooth;
        float arg[12];
        struct {
            int x, y;
            float covered;
        } seen[8];
    } layers[] = {
        {0, {0, 0, 0, 0, 0.2f, 0.075f, 0.04f, 0.05f, 0.12f, 0.15f, 0.04f, 0.075f}, {{1, 150, 0.835f}, {26, 159, 0.314f}, {199, 155, 0.281f}, {199, 154, 0.572f}, {195, 9, 0.286f}, {198, 16, 0.727f}, {4, 1, 0.675f}, {6, 0, 0.74f}}},
        {1, {0, 0, 0, 0, 0.305733f, 0.11465f, 0.061147f, 0.076433f, 0.18344f, 0.2293f, 0.061147f, 0.11465f}, {{15, 157, 0.487f}, {23, 158, 0.821f}, {199, 153, 0.703f}, {191, 159, 0.902f}, {174, 0, 0.738f}, {169, 0, 0.89f}, {2, 2, 0.15f}, {0, 10, 0.78f}}},
        /* two corners that meet */
        {1, {0, 0, 0.189333f, 1, 0.764332f, 0.955416f, 0.003822f, 0.004777f, 0.611466f, 0.764332f, 0.458599f, 0.573249f}, {{27, 128, 0.682f}, {28, 129, 0.704f}, {113, 159, 0.242f}, {199, 94, 0.493f}, {191, 45, 0.717f}, {198, 73, 0.39f}, {48, 1, 0.156f}, {53, 1, 0.771f}}}};
    for (int n = 0; n < 3; ++n) {
        const float *arg = layers[n].arg;
        for (int i = 0; i < 8; ++i)
            assert(fabsf(pixel(layers[n].smooth, arg, layers[n].seen[i].x, layers[n].seen[i].y) - layers[n].seen[i].covered) < 0.004f);
        for (int size = 1; size < 40; size *= 3) /* the same without the short way for pixels far from the edge, also in larger steps */
            for (int y = 0; y < HIGH; ++y)
                for (int x = 0; x < WIDE; ++x) {
                    const float u = (x + 0.5f) / WIDE, v = (y + 0.5f) / HIGH, du = (float)size / WIDE, dv = (float)size / HIGH;
                    const float beside[4] = {x & 1 ? -du : du, 0, 0, y & 1 ? -dv : dv};
                    float least = 1;
                    for (int k = 0; k < 4; ++k) {
                        const float d = rv_uneven_field(layers[n].smooth, arg, k, u, v);
                        const float step = fabsf(rv_uneven_field(layers[n].smooth, arg, k, u + beside[0], v) - d) +
                                           fabsf(rv_uneven_field(layers[n].smooth, arg, k, u, v + beside[3]) - d);
                        least = fminf(least, 0.5f - d / fmaxf(step, 1e-6f));
                    }
                    assert(fabsf(rv_uneven_coverage(layers[n].smooth, arg, u, v, beside) - fmaxf(least, 0)) < 1e-4f);
                }
    }
    /* All of it is inside but the corners, and nothing is beyond its sides, where a border's inner edge reads it. */
    assert(pixel(0, layers[0].arg, 100, 80) == 1 && pixel(0, layers[0].arg, 0, 80) > 0.999f && pixel(0, layers[0].arg, 100, 0) > 0.999f);
    assert(pixel(0, layers[0].arg, 0, 159) == 0 && pixel(0, layers[0].arg, -1, 80) < 0.001f && pixel(0, layers[0].arg, 100, 160) < 0.001f);
    /* The inner edge of a border of 12 around a layer of 30 x 20: there is no room inside. */
    static const float thick[12] = {0, 0, 0, 0, 0.0833333f, -0.125f, 0.5f, -0.125f, 0.0833333f, -0.125f, 0.0833333f, -0.125f};
    static const float beside[4] = {1.0f / 6, 0, 0, -0.25f};
    for (int y = 0; y < 20; ++y)
        for (int x = 0; x < 30; ++x)
            assert(rv_uneven_coverage(0, thick, (x + 0.5f - 12) / 6, (y + 0.5f - 12) / -4, beside) == 0);
    puts("PASS rectangle with a radius for each corner");
    return 0;
}
