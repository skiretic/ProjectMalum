#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include "../../drivers/v3d71/metal/compositor/triangle_edge.h"

/* How the renderer did it before: from the first vertex, whichever that is. */
static float from_first(float ax, float ay, float bx, float by, float y) {
    const float dx = bx - ax, dy = by - ay;
    return (dx * (y - ay) + dy * ax) / dy;
}

int main(void) {
    int gaps_before = 0;
    srand(1);
    for (int n = 0; n < 200000; ++n) {
        /* a rectangle's diagonal, at places and sizes of icons */
        const float x = (float)(rand() % 10000) / 7, y = (float)(rand() % 6000) / 9, w = 1 + (float)(rand() % 900) / 11;
        const float h = 1 + (float)(rand() % 900) / 13, at = floorf(y + h * (float)(rand() % 100) / 100) + 0.5f;
        if (at <= y || at >= y + h) continue;
        const float down = rv_edge_x(x, y + h, x + w, y, at), up = rv_edge_x(x + w, y, x, y + h, at);
        assert(down == up); /* so ceil(down - 0.5) starts right where ceil(up - 0.5) - 1 ends */
        assert(down >= x - 1e-3f && down <= x + w + 1e-3f);
        gaps_before += ceilf(from_first(x, y + h, x + w, y, at) - 0.5f) != ceilf(from_first(x + w, y, x, y + h, at) - 0.5f);
    }
    assert(gaps_before > 0); /* the test covers the fault */
    puts("PASS both triangles at an edge see it at the same place");
}
