#pragma once

/* Where the line from one vertex to another crosses the height y. Two triangles that share the edge have it in opposite
 * directions. Both must get the same number, or rounding leaves pixels on the edge to neither (a line across every
 * rectangle), so it always starts at the upper end. */
static inline float rv_edge_x(float ax, float ay, float bx, float by, float y) {
    if (ay > by) return bx + (ax - bx) * ((y - by) / (ay - by));
    return ax + (bx - ax) * ((y - ay) / (by - ay));
}
