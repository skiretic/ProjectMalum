// SPDX-License-Identifier: MIT
/* CPU rasteriser: glass, for a desktop without a GPU. NOT WRITTEN YET: until then a pane draws nothing, and the copy of what is
 * behind it goes from level to level without a blur.
 * Part of MalumV3DMetal.m, which is compiled as a whole. */

enum { RV_GLASS_LEVELS = 12 };
typedef struct {
    const uint8_t *base; /* in the format of R->t0 */
    size_t pitch;
    int w, h;
} RvGlassLevel;

/* What comes with the draw of a pane ("glass_background_*"). Image 0 is R->t0, image 1, if there is one, R->t1. */
typedef struct RvGlass {
    const char *name;         /* of the fragment function */
    const uint8_t *bytes[10]; /* the fragment buffers 1 to 9, or NULL */
    size_t length[10];
    RvGlassLevel level[RV_GLASS_LEVELS]; /* of image 0 */
    int levels;
} RvGlass;

/* Before the rows of a pane, once. Returns 0 if it can't be drawn; it is left out then. */
static int rv_glass_setup(const RvRaster *R, RvGlass *g) {
    (void)R;
    return g->levels > 0;
}

/* n pixels of row y from x on, all inside the drawn triangle; row: the target's bytes of that row. Rows come from several
 * threads. at: the draw's two coordinates at the first pixel, u0, v0, u1, v1; right, down: their change from pixel to pixel.
 * rv_dst_read, rv_blend and rv_dst_write read, blend and write a pixel. */
static void rv_glass_row(const RvRaster *R, uint8_t *row, int x, int n, int y, const float at[4], const float right[4],
                         const float down[4]) {
    (void)R, (void)row, (void)x, (void)n, (void)y, (void)at, (void)right, (void)down;
}

/* The passes "variable_blur_downsample_frag_lph" and "variable_blur_clamp_downsample_frag_lph" (R->blurName), which come before
 * a pane is drawn. rv_glass_level_pixel gives a pixel's color, premultiplied BGRA (rv_pack_f4); u, v: its place in R->t0, 0 to 1.
 * R->t0 is image 0 as the draw binds it. R->blurBytes: fragment buffer 1. */
static uint32_t rv_glass_level_pixel(const RvRaster *R, float u, float v) {
    return rv_sample(&R->t0, u, v);
}
