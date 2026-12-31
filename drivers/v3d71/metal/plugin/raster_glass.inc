// SPDX-License-Identifier: MIT
/* CPU rasteriser: glass, for a desktop without a GPU: what a pane does with the picture behind it, and the pass that prepares
 * that picture. Found from pictures that a Mac's GPU made (ca_draws glass) while single bytes of the draw's buffers were changed
 * (POKE) or another picture was put behind the pane (READS). Over a whole pane, 70941 places in half floats, the largest error is
 * 0.32 of 255, dark 0.32, with style 1 0.46; the system's own kinds (ca_draws glass variant=2, BENDS=1 TINT=.5) at most 0.84.
 * Part of MalumV3DMetal.m, which is compiled as a whole. */

enum { RV_GLASS_LEVELS = 12, RV_GLASS_TEXELS = 160 };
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
    /* from here on: found out by rv_glass_setup */
    NSUInteger pf;   /* image 0 */
    int computed;    /* the shape is computed from shape[]; otherwise it comes from image 1 */
    float shape[12]; /* as rv_sdf_image takes it; [2] says which: 4 one radius, 5 four, below 0 what is around the pane */
    float round;     /* nothing is round further than this from the end of a side */
    RvTex field;     /* the shape's picture */
    struct RvGlassBlur {
        int from;    /* the sharper one of the two levels that are mixed, */
        float mix;   /* how much of the next one, */
        float aside; /* and how far from the pixel's place the two samples are taken, in texels of level 0 */
    } blur[2];
    int blurs;             /* 2: the picture is blurred twice, and mixed for each of red, green and blue: */
    float lighter, darker; /* how much of the second one, where that is lighter and where it is darker */
    float bend, slope, into[4]; /* near the edge the picture is read from further in: how far, and over what depth */
    float32x4_t col[4]; /* red, green and blue to red, green and blue, and what is added */
    float dim, dimmed;  /* how much bright places behind the pane are darkened, and how much of that is mixed in */
    float most, scale;  /* the brightest color, and the display's scale for it */
    float line
        [7]; /* the line around the pane: direction 0, 1, width 2, cosine 3, bend 4, place 5, strength 6 */
} RvGlass;

/* ---- the picture behind the pane ---- */
static inline float32x4_t rv_level_read(NSUInteger pf, const RvGlassLevel *l, int x, int y) {
    x = x < 0 ? 0 : x >= l->w ? l->w - 1 : x;
    y = y < 0 ? 0 : y >= l->h ? l->h - 1 : y;
    const uint8_t *row = l->base + (size_t)y * l->pitch;
    if (pf == 115u) return vcvt_f32_f16(vld1_f16((const __fp16 *)(const void *)(row + (size_t)x * 8u)));
    const uint32_t c = pf == 80u || pf == 81u ? ((const uint32_t *)(const void *)row)[x]
                                              : malum_read_alpha(row, NULL, (NSUInteger)x, pf);
    const uint32x4_t rgba = {c >> 16 & 255u, c >> 8 & 255u, c & 255u, c >> 24};
    return vmulq_n_f32(vcvtq_f32_u32(rgba), 1.0f / 255.0f);
}
/* A place between texels, in 256ths as an M1 Pro rounds it (gpu_steps.m) */
static inline int rv_texel_256ths(float at, int size) {
    return (int)rv_floorf((at * (float)size - 0.5f) * 256.0f + 0.5f);
}
static inline float32x4_t rv_glass_between(float32x4_t a, float32x4_t b, int part) {
    return vfmaq_n_f32(a, vsubq_f32(b, a), (float)part * (1.0f / 256.0f));
}
static float32x4_t rv_glass_bilinear(NSUInteger pf, const RvGlassLevel *l, float u, float v) {
    const int x = rv_texel_256ths(u, l->w), y = rv_texel_256ths(v, l->h), i = x >> 8, j = y >> 8;
    return rv_glass_between(
        rv_glass_between(rv_level_read(pf, l, i, j), rv_level_read(pf, l, i + 1, j), x & 255),
        rv_glass_between(rv_level_read(pf, l, i, j + 1), rv_level_read(pf, l, i + 1, j + 1), x & 255),
        y & 255);
}
/* The same where there is nothing outside of the picture, not even alpha */
static inline float32x4_t rv_level_read_or_none(NSUInteger pf, const RvGlassLevel *l, int x, int y) {
    return x < 0 || y < 0 || x >= l->w || y >= l->h ? vdupq_n_f32(0.0f) : rv_level_read(pf, l, x, y);
}
static float32x4_t rv_glass_bilinear_or_none(NSUInteger pf, const RvGlassLevel *l, float u, float v) {
    const int x = rv_texel_256ths(u, l->w), y = rv_texel_256ths(v, l->h), i = x >> 8, j = y >> 8;
    if (i >= 0 && j >= 0 && i + 1 < l->w && j + 1 < l->h) return rv_glass_bilinear(pf, l, u, v);
    const float32x4_t above = rv_glass_between(rv_level_read_or_none(pf, l, i, j),
                                               rv_level_read_or_none(pf, l, i + 1, j), x & 255);
    const float32x4_t below = rv_glass_between(rv_level_read_or_none(pf, l, i, j + 1),
                                               rv_level_read_or_none(pf, l, i + 1, j + 1), x & 255);
    return rv_glass_between(above, below, y & 255);
}
/* The blurred picture at one place: two samples on a diagonal, or one, each from two levels */
static float32x4_t rv_glass_once_blurred(const RvGlass *g, const struct RvGlassBlur *b, float u, float v) {
    const float du = b->aside / (float)g->level[0].w, dv = b->aside / (float)g->level[0].h;
    float32x4_t sum = vdupq_n_f32(0.0f);
    for (int k = 0; k < (b->mix > 0.0f ? 2 : 1); ++k) {
        const RvGlassLevel *l = &g->level[b->from + k];
        float32x4_t both = rv_glass_bilinear(g->pf, l, u + du, v + dv);
        both = vaddq_f32(both, b->aside != 0.0f ? rv_glass_bilinear(g->pf, l, u - du, v - dv) : both);
        sum = vfmaq_n_f32(sum, both, 0.5f * (k ? b->mix : 1.0f - b->mix));
    }
    return sum;
}
static inline float32x4_t rv_glass_plain(float32x4_t c) { /* not premultiplied */
    const float a = vgetq_lane_f32(c, 3);
    return a >= 0.999f || a <= 0.0f ? c : vmulq_n_f32(c, 1.0f / a);
}
static inline float32x4_t rv_glass_two(const RvGlass *g, float32x4_t a, float32x4_t b) {
    const float32x4_t more = vbslq_f32(vcgtq_f32(b, a), vdupq_n_f32(g->lighter), vdupq_n_f32(g->darker));
    return vfmaq_f32(a, vsubq_f32(b, a), more);
}
/* Not premultiplied. du, dv: how much further in the first one is read */
static float32x4_t rv_glass_blurred(const RvGlass *g, float u, float v, float du, float dv) {
    const float32x4_t c = rv_glass_plain(rv_glass_once_blurred(g, &g->blur[0], u + du, v + dv));
    return g->blurs < 2 ? c : rv_glass_two(g, c, rv_glass_plain(rv_glass_once_blurred(g, &g->blur[1], u, v)));
}

/* ---- the pane's color ---- */
static inline float32x4_t rv_glass_color(const RvGlass *g, float32x4_t c) {
    if (g->dim != 0.0f) { /* the brighter, the darker, and a little more colorful with it */
        /* Rec. 709's weights: with those of Rec. 601 a dark pane is 6.1 of 255 off instead of 0.32. 0.3: 0.27 and 0.33 give 0.61.
         * Held in 0 to 1, and mixed in afterwards: 6 flat colors, 5 values of dim and 8 of dimmed, at most 0.23 off. With dimmed as
         * a factor of dim it was up to 2.3 off between 0 and 1, and without the limits 103 for dim 1.6. */
        const float32x4_t weights = {0.2126f, 0.7152f, 0.0722f, 0.0f};
        const float grey = vaddvq_f32(vmulq_f32(c, weights)), less = rv_satf(g->dim * grey);
        const float32x4_t l = vdupq_n_f32(grey);
        const float32x4_t dark = vmulq_n_f32(vfmaq_n_f32(l, vsubq_f32(c, l), 1.0f + 0.3f * less), 1.0f - less);
        c = vfmaq_n_f32(c, vsubq_f32(dark, c), g->dimmed);
    }
    return vfmaq_laneq_f32(vfmaq_laneq_f32(vfmaq_laneq_f32(g->col[3], g->col[0], c, 0), g->col[1], c, 1),
                           g->col[2], c, 2);
}
/* An opaque pixel. c: red, green, blue */
static inline void rv_glass_write(const RvRaster *R, const RvGlass *g, uint8_t *row, int x, int y,
                                  float32x4_t c) {
    c = vmulq_n_f32(vminq_f32(c, vdupq_n_f32(g->most)), g->scale);
    c = vsetq_lane_f32(1.0f, c, 3);
    if (R->wmask == 15u && R->dstPf == 115u && !R->dstAlpha) {
        vst1_f16((__fp16 *)(void *)(row + (size_t)x * 8u), vcvt_f16_f32(c));
        return;
    }
    const uint32x4_t q =
        vcvtq_u32_f32(vfmaq_n_f32(vdupq_n_f32(0.5f), vminq_f32(c, vdupq_n_f32(1.0f)), 255.0f));
    uint32_t to = vgetq_lane_u32(q, 3) << 24 | vgetq_lane_u32(q, 0) << 16 | vgetq_lane_u32(q, 1) << 8 |
                  vgetq_lane_u32(q, 2);
    if (R->wmask != 15u) to = rv_apply_wmask(R->wmask, to, rv_dst_read(R, row, x, y));
    rv_dst_write(R, row, x, y, to);
}

/* ---- the shape ---- */
static inline void rv_glass_shape(const RvGlass *g, float s, float t, float sd[4]) {
    if (!g->computed) {
        rv_sample_h4(&g->field, s, t, sd);
        return;
    }
    const int corner = __builtin_fabsf(s) > g->shape[0] - g->round && __builtin_fabsf(t) > g->shape[1] - g->round;
    rv_sdf_image(!corner ? RV_IN_RSD : g->shape[2] == 5.0f ? RV_IN_USD : RV_IN_SCD, s, t, g->shape, sd);
}
/* One of the two lights on the line, from opposite sides. facing: cosine to the direction */
static inline float rv_pane_line_lamp(const RvGlass *g, float facing, float covered) {
    const float most = 1.0f - g->line[3];
    const float light = most > 0.0f ? rv_satf((facing - g->line[3]) / most) * covered : 0.0f;
    return light <= 0.0f ? 0.0f : light / (1.0f + g->line[4] * (1.0f - light));
}
/* How much further in the picture is read for a pixel with this shape: like the edge of a lens whose section is a circle */
static inline void rv_glass_further(const RvGlass *g, const float sd[4], float to[2]) {
    const float at = g->bend == 0.0f ? 0.0f : sd[0] >= 0.0f ? 1.0f : rv_satf(1.0f + sd[0] * g->slope);
    const float by = at > 0.0f ? g->bend * (1.0f - __builtin_sqrtf(1.0f - at * at)) : 0.0f;
    to[0] = (g->into[0] * sd[1] + g->into[2] * sd[2]) * by, to[1] = (g->into[1] * sd[1] + g->into[3] * sd[2]) * by;
}
/* A pixel at the edge, or outside. u, v: its place in image 0; s, t: in the shape */
static void rv_glass_edge(const RvRaster *R, const RvGlass *g, uint8_t *row, int x, int y, float u, float v,
                          float s, float t, const float right[2], const float down[2], float deep) {
    float sd[4], beside[4], below[4];
    rv_glass_shape(g, s, t, sd);
    if (sd[3] <= 0.0f) return;
    if (sd[0] < deep && sd[3] >= 1.0f && (!R->blendOn || rv_source_over(R))) { /* only bent */
        float in[2];
        rv_glass_further(g, sd, in);
        rv_glass_write(R, g, row, x, y, rv_glass_color(g, rv_glass_blurred(g, u, v, in[0], in[1])));
        return;
    }
    const float a = x & 1 ? -1.0f : 1.0f,
                b = y & 1 ? -1.0f : 1.0f; /* Metal's fwidth, in a square of 2 x 2 pixels */
    rv_glass_shape(g, s + a * right[0], t + a * right[1], beside);
    rv_glass_shape(g, s + b * down[0], t + b * down[1], below);
    const float step =
        __builtin_fmaxf(__builtin_fabsf(beside[0] - sd[0]) + __builtin_fabsf(below[0] - sd[0]), 1e-6f);
    const float inside = rv_satf(0.5f - sd[0] / step), across = sd[0] + g->line[5];
    const float band = rv_satf(0.5f - across / step) * rv_satf(0.5f + (across + g->line[2]) / step);
    float line = 0.0f;
    if (band > 0.0f) {
        const float facing = sd[1] * g->line[0] + sd[2] * g->line[1];
        line = rv_satf(rv_pane_line_lamp(g, facing, band) + rv_pane_line_lamp(g, -facing, band));
    }
    const float alpha = line + (1.0f - line) * inside;
    if (alpha <= 0.0f) return;
    float32x4_t c = vdupq_n_f32(0.0f);
    if (inside > 0.0f) {
        float in[2];
        rv_glass_further(g, sd, in);
        c = rv_glass_color(g, rv_glass_blurred(g, u, v, in[0], in[1]));
    }
    if (alpha < 1.0f || line > 0.0f) {
        /* The line lies on the sharp picture, or on the pane where that is darker (lighter, if the line is light). */
        const float32x4_t sharp = rv_glass_plain(rv_glass_bilinear(g->pf, &g->level[0], u, v)),
                          pane = rv_glass_color(g, sharp);
        const float32x4_t under = g->line[6] < 0.0f ? vminq_f32(sharp, pane) : vmaxq_f32(sharp, pane);
        const float32x4_t beyond = vfmaq_n_f32(sharp, vsubq_f32(under, sharp), line);
        c = vfmaq_n_f32(beyond, vsubq_f32(c, beyond), inside);
        /* 3 - 2 c: without it 12.3 of 255 off */
        const float32x4_t bend = vmulq_f32(c, vfmsq_n_f32(vdupq_n_f32(3.0f), c, 2.0f));
        c = vfmaq_n_f32(c, bend, g->line[6] * line);
        c = vfmsq_n_f32(c, sharp, 1.0f - alpha);
    }
    /* -0.75: on black, however strong the line is, it was -0.375 where alpha is 1/2 and -0.25 where that is 1/3 */
    c = vmulq_n_f32(vmaxq_f32(vminq_f32(c, vdupq_n_f32(g->most * alpha)), vdupq_n_f32(-0.75f * alpha)),
                    g->scale);
    if (R->wmask == 15u &&
        (!R->blendOn || rv_source_over(R))) { /* exactly: the line takes light away, below 0 */
        const float rest = R->blendOn ? 1.0f - alpha : 0.0f;
        c = vsetq_lane_f32(alpha, c, 3);
        if (R->dstPf == 115u && !R->dstAlpha) {
            __fp16 *to = (__fp16 *)(void *)(row + (size_t)x * 8u);
            vst1_f16(to, vcvt_f16_f32(vfmaq_n_f32(c, vcvt_f32_f16(vld1_f16(to)), rest)));
            return;
        }
        const uint32_t d = rv_dst_read(R, row, x, y);
        const uint32x4_t rgba = {d >> 16 & 255u, d >> 8 & 255u, d & 255u, d >> 24};
        c = vfmaq_n_f32(c, vcvtq_f32_u32(rgba), rest * (1.0f / 255.0f));
        rv_dst_write(R, row, x, y,
                     rv_pack_f4(vgetq_lane_f32(c, 2), vgetq_lane_f32(c, 1), vgetq_lane_f32(c, 0),
                                vgetq_lane_f32(c, 3)));
        return;
    }
    const uint32_t d = rv_dst_read(R, row, x, y);
    const uint32_t from = rv_pack_f4(vgetq_lane_f32(c, 2), vgetq_lane_f32(c, 1), vgetq_lane_f32(c, 0), alpha);
    rv_dst_write(R, row, x, y, rv_apply_wmask(R->wmask, rv_blend(R, from, d), d));
}

/* Before the rows of a pane, once. Returns 0 if it can't be drawn; it is left out then. */
static int rv_glass_setup(const RvRaster *R, RvGlass *g) {
    g->computed = !strncmp(g->name ? g->name : "", "glass_background_sdf", 20);
    const uint8_t *b = g->bytes[1];
    const size_t first = g->computed ? 48 : 0; /* the numbers of the shape come before the others */
    if (g->levels <= 0 || !b || g->length[1] < first + 240) return 0;
    if (g->computed) {
        memcpy(g->shape, b, sizeof(g->shape));
        /* A draw for what is around the pane: poked to -4 or -20 in the pane's own draws, those left nothing either. */
        if (g->shape[2] < 0.0f) return 0;
        float largest = __builtin_fabsf(g->shape[10]);
        for (int k = 8; k < 12 && g->shape[2] == 5.0f; ++k)
            largest = __builtin_fmaxf(largest, __builtin_fabsf(g->shape[k]));
        g->round = 1.6f * largest; /* a continuous corner begins 1.53 radii before the end of the side */
    } else {
        if (!R->hasT1 || R->t1.pf != 115u) return 0;
        g->field = R->t1;
        g->field.linear = 1;
    }
    g->pf = R->t0.pf;
    __fp16 h[77];
    memcpy(h, b + first + 80, sizeof(h)); /* the matrix, and from h[40] on the rest */
    const __fp16 *k = h + 40;
    for (int c = 0; c < 4; ++c)
        g->col[c] = (float32x4_t){h[c], h[4 + c], h[8 + c], 0.0f};
    for (int i = 0; i < 7; ++i)
        g->line[i] = k[26 + i];
    float extra[5] = {0, 0, 0, 1, 0};
    if (g->bytes[9] && g->length[9] >= sizeof(extra)) memcpy(extra, g->bytes[9], sizeof(extra));
    g->most = rv_isfinite(extra[3]) && extra[3] > 0.0f ? extra[3] : 1.0f;
    g->dimmed = rv_isfinite((float)k[11]) ? (float)k[11] : 0.0f;
    g->dim = rv_isfinite(extra[4]) && extra[4] > 0.0f && g->dimmed != 0.0f ? extra[4] : 0.0f;
    __fp16 scale = 1;
    if (g->bytes[6] && g->length[6] >= sizeof(scale)) memcpy(&scale, g->bytes[6], sizeof(scale));
    g->scale = scale > 0 && scale < 64 ? (float)scale : 1.0f;
    /* The picture behind is blurred twice, and each blur is a place between the levels. The first has the radius in the float at 40 (of the
     * numbers after the shape) times the half at 160, and is one sample; the second has that in the half at 226 and is two samples, a quarter
     * of the level aside, and is there only if byte 21 of buffer 9 says so. Of the second one h(232) is taken, of the rest h(228) where it is
     * lighter and h(230) where it is darker, for red, green and blue alone: 29 sets of these three with flat levels, exact to 0.001.
     * With "NSGlassTintAmount" not set h(232) is 1, so only the second is seen.
     * The place between the levels: at 768 radii up to 4 and 11 more up to 40 it always was a whole 64th (an M1 Pro rounds it down, also for
     * a shader of our own, gpu_steps.m). log2(c + b r^p), fitted to where the 64 steps begin, gave c 1, b 0.5, p 1 below a radius of 2 and
     * c 0, b 1, p 1 from 2 to 4; 11 of the 768 are one 64th off, right at a step.
     * A quarter: with noise for the levels, 18 radii, at most 0.78 of 255 off; 0.24 and 0.26 of the level 1.8 and 1.9. */
    float ramp[12];
    memcpy(ramp, b + first, sizeof(ramp));
    const float radius[2] = {ramp[10] * k[0], k[33]};
    const int twice = g->bytes[9] && g->length[9] >= 22 && g->bytes[9][21];
    for (int i = 0; i < 2; ++i) {
        const float blur = radius[i] > 0 && rv_isfinite(radius[i]) ? radius[i] : 0.0f;
        const float at = blur < 2.0f ? __builtin_log2f(1.0f + 0.5f * blur) : __builtin_log2f(blur);
        const float held = rv_floorf(at * 64.0f) * (1.0f / 64.0f);
        struct RvGlassBlur *to = &g->blur[i];
        to->aside = i ? 0.25f * at : 0.0f;
        to->from = held < (float)(g->levels - 1) ? (int)held : g->levels - 1;
        to->mix = to->from + 1 < g->levels ? held - (float)to->from : 0.0f;
    }
    g->lighter = k[36] + (1.0f - k[36]) * k[34], g->darker = k[36] + (1.0f - k[36]) * k[35];
    g->blurs = twice && (g->lighter != 0.0f || g->darker != 0.0f) ? 2 : 1;
    if (g->blurs == 2 && g->lighter == 1.0f && g->darker == 1.0f) g->blur[0] = g->blur[1], g->blurs = 1, g->bend = 0.0f;
    /* Within 1 / f(20) of the edge the first blur is read from further in, by f(16) times 1 - sqrt(1 - x x), x from 0 there to 1 at the edge;
     * the matrix f(0) makes places in the picture of it. Seen with a picture of places behind the pane: at most 0.1 pixel off, with 5 pairs of
     * numbers. The second blur isn't: with it read there as well a pane was up to 40 of 255 off, without 0.5.
     * An infinite slope: no pixel inside is that near to the edge. */
    g->slope = ramp[5] > 0.0f ? ramp[5] : 0.0f;
    g->bend = rv_isfinite(ramp[4]) && g->slope > 0.0f && rv_isfinite(g->slope) ? ramp[4] : 0.0f;
    memcpy(g->into, ramp, sizeof(g->into));
    return 1;
}

/* The next pixel of a row, from lines of texels that are mixed already */
static inline __attribute__((always_inline)) float32x4_t
rv_glass_mixed(const float32x4_t lines[4][RV_GLASS_TEXELS], int at[4], const int step[4], const int count) {
    float32x4_t c = vdupq_n_f32(0.0f);
    for (int i = 0; i < count; ++i) {
        const float32x4_t *t = &lines[i][at[i] >> 16];
        const float32x4_t one = i ? vaddq_f32(c, t[0]) : t[0];
        c = vfmaq_f32(one, vsubq_f32(t[1], t[0]), vcvtq_n_f32_s32(vdupq_n_s32(at[i] >> 8 & 255), 8));
        at[i] += step[i];
    }
    return c;
}
typedef struct {
    float32x4_t lines[4][RV_GLASS_TEXELS];
    int at[4], step[4], count, solid;
} RvGlassLines;
static inline __attribute__((always_inline)) void
rv_glass_pixels(const RvGlass *shared, uint8_t *row, int x, int n, const RvGlassLines *one, const RvGlassLines *two,
                const int count, const int halves) {
    const RvGlass g = *shared;
    int at[4], more[4], step[4], stride[4];
    memcpy(at, one->at, sizeof(at)), memcpy(step, one->step, sizeof(step));
    if (two) memcpy(more, two->at, sizeof(more)), memcpy(stride, two->step, sizeof(stride));
    const float32x4_t most = vdupq_n_f32(halves ? g.most : g.most * g.scale > 1.0f ? 1.0f / g.scale : g.most);
    const float32x4_t scale = vdupq_n_f32(halves ? g.scale : g.scale * 255.0f);
    for (int k = 0; k < n; ++k) {
        float32x4_t c = rv_glass_mixed(one->lines, at, step, count);
        if (two) c = rv_glass_two(&g, c, rv_glass_mixed(two->lines, more, stride, 4));
        c = vmulq_f32(vminq_f32(rv_glass_color(&g, c), most), scale);
        if (halves)
            vst1_f16((__fp16 *)(void *)(row + (size_t)(x + k) * 8u),
                     vcvt_f16_f32(vsetq_lane_f32(1.0f, c, 3)));
        else {
            const uint32x4_t q = vcvtaq_u32_f32(c);
            ((uint32_t *)(void *)row)[x + k] =
                0xff000000u | vgetq_lane_u32(q, 0) << 16 | vgetq_lane_u32(q, 1) << 8 | vgetq_lane_u32(q, 2);
        }
    }
}

/* How many pixels one set of lines of texels is good for */
static int rv_glass_fit(const RvGlass *g, const struct RvGlassBlur *b, int n, float du) {
    const float last = __builtin_fabsf(du) * (float)g->level[b->from].w;
    /* No more than 512 pixels at once: the steps are rounded, and that must not add up to a hundredth of a texel. */
    const int all = n < 512 ? n : 512;
    return last * (float)all < (float)(RV_GLASS_TEXELS - 4) ? all : (int)((float)(RV_GLASS_TEXELS - 4) / last);
}
/* The texels that m pixels of a row need for one of the blurs, mixed from the lines above and below */
static inline __attribute__((always_inline)) void
rv_glass_lines(const RvGlass *g, const struct RvGlassBlur *b, int m, float u, float v, float du, RvGlassLines *to) {
    const NSUInteger pf = g->pf;
    const float su = b->aside / (float)g->level[0].w, sv = b->aside / (float)g->level[0].h;
    float32x4_t least = vdupq_n_f32(1.0f); /* its last lane: the picture's alpha */
    const int taps = b == &g->blur[0] && b->aside == 0.0f ? 1 : 2; /* two samples in the same place are one */
    to->count = taps == 1 || (b->mix <= 0.0f && g->blurs < 2) ? 2 : 4;
    for (int i = 0; i < to->count; ++i) { /* places with 16 bits after the point, so that the end of the row is right as well */
        const int next = i >= taps; /* the second level; without one it is the first again and counts nothing */
        const RvGlassLevel *l = &g->level[b->from + (b->mix > 0.0f && next)];
        const float side = taps == 2 && i & 1 ? -1.0f : 1.0f, weight = (next ? b->mix : 1.0f - b->mix) / (float)taps;
        const float begin = (u + side * su) * (float)l->w - 0.5f, change = du * (float)l->w;
        const float end = begin + change * (float)(m - 1);
        const int lowest = (int)rv_floorf(__builtin_fminf(begin, end) - 0.01f),
                  highest = (int)rv_floorf(__builtin_fmaxf(begin, end) + 0.01f) + 1;
        const int j = rv_texel_256ths(v + side * sv, l->h);
        for (int k = lowest; k <= highest && k - lowest < RV_GLASS_TEXELS; ++k) {
            const float32x4_t c = rv_glass_between(rv_level_read(pf, l, k, j >> 8),
                                                   rv_level_read(pf, l, k, (j >> 8) + 1), j & 255);
            least = vminq_f32(least, vdupq_laneq_f32(c, 3));
            to->lines[i][k - lowest] = vmulq_n_f32(c, weight);
        }
        to->at[i] = (int)((begin - (float)lowest) * 65536.0f + 128.0f),
        to->step[i] = (int)rv_floorf(change * 65536.0f + 0.5f);
    }
    to->solid = vminvq_f32(least) >= 0.999f;
}
/* The inside of a pane, where a row of pixels reads one row of places: the lines of texels above and below are mixed once.
 * in: how much further in the first blur is read, the same for all of them. */
static void rv_pane_middle_row(const RvRaster *R, const RvGlass *g, uint8_t *row, int x, int n, int y, float u,
                            float v, float du, const float in[2]) {
    int fit = rv_glass_fit(g, &g->blur[0], n, du);
    if (g->blurs > 1) {
        const int other = rv_glass_fit(g, &g->blur[1], n, du);
        fit = other < fit ? other : fit;
    }
    if (fit < 1) {
        for (int i = 0; i < n; ++i)
            rv_glass_write(R, g, row, x + i, y, rv_glass_color(g, rv_glass_blurred(g, u + du * (float)i, v, in[0], in[1])));
        return;
    }
    const int bytes = R->wmask == 15u && (R->dstPf == 80u || R->dstPf == 81u);
    const int halves = R->wmask == 15u && R->dstPf == 115u && !R->dstAlpha;
    for (; n > 0; n -= fit, x += fit, u += du * (float)fit) {
        const int m = n < fit ? n : fit;
        RvGlassLines one, two;
        rv_glass_lines(g, &g->blur[0], m, u + in[0], v + in[1], du, &one);
        if (g->blurs > 1) rv_glass_lines(g, &g->blur[1], m, u, v, du, &two);
        if ((halves || bytes) && one.solid && (g->blurs < 2 || two.solid)) { /* the usual ones, without a question for each pixel */
            if (g->blurs > 1)
                halves ? rv_glass_pixels(g, row, x, m, &one, &two, 2, 1) : rv_glass_pixels(g, row, x, m, &one, &two, 2, 0);
            else if (one.count == 4)
                halves ? rv_glass_pixels(g, row, x, m, &one, NULL, 4, 1) : rv_glass_pixels(g, row, x, m, &one, NULL, 4, 0);
            else
                halves ? rv_glass_pixels(g, row, x, m, &one, NULL, 2, 1) : rv_glass_pixels(g, row, x, m, &one, NULL, 2, 0);
        } else
            for (int k = 0; k < m; ++k) {
                float32x4_t c = rv_glass_plain(rv_glass_mixed(one.lines, one.at, one.step, one.count));
                if (g->blurs > 1) c = rv_glass_two(g, c, rv_glass_plain(rv_glass_mixed(two.lines, two.at, two.step, two.count)));
                rv_glass_write(R, g, row, x + k, y, rv_glass_color(g, c));
            }
    }
}

/* How many of the next n pixels of a row have the same distance and direction as the first, as far as that is easily said */
static int rv_glass_alike(const RvGlass *g, float s, float t, float ds, float dt, int n) {
    if (dt != 0.0f || ds == 0.0f) return 0;
    if (g->computed) { /* between the corners, and nearer to the upper or lower side than to the others */
        const float into = g->shape[1] - __builtin_fabsf(t);
        if (into < 0.0f) return 0;
        const float half = g->shape[0] - (into > g->round ? into : g->round) - 1.0f;
        if (__builtin_fabsf(s) >= half) return 0;
        const int run = (int)(((ds > 0.0f ? half : -half) - s) / ds);
        return run < n ? run : n;
    }
    const RvTex *f = &g->field; /* the texels of both rows that are read */
    const float at = s * (float)f->w - 0.5f, step = ds * (float)f->w;
    const int j = (int)rv_floorf(t * (float)f->h - 0.5f);
    const int k = (int)rv_floorf(at);
    if (step <= 0.0f || k < 0 || k >= f->w || j < 0 || j + 1 >= f->h || (size_t)(j + 2) * f->pitch > f->len) return 0;
    const uint64_t *a = (const uint64_t *)(const void *)(f->base + (size_t)j * f->pitch),
                   *b = (const uint64_t *)(const void *)((const uint8_t *)a + f->pitch);
    const uint64_t above = a[k], below = b[k];
    int last = k;
    while (last + 1 < f->w && a[last + 1] == above && b[last + 1] == below && (float)last < at + step * (float)n + 1.0f)
        ++last;
    const int run = (int)(((float)last - at) / step);
    return run < n ? run : n;
}

/* n pixels of row y from x on, all inside the drawn triangle; row: the target's bytes of that row. Rows come from several
 * threads. at: the draw's two coordinates at the first pixel, u0, v0, u1, v1; right, down: their change from pixel to pixel. */
static void rv_glass_row(const RvRaster *R, uint8_t *row, int x, int n, int y, const float at[4],
                         const float right[4], const float down[4]) {
    const RvGlass *g = R->glass;
    const int p = g->computed ? 2 : 0, q = 2 - p; /* where the picture's place is, and the shape's */
    const float u = at[p], v = at[p + 1], du = right[p], dv = right[p + 1];
    const float s = at[q], t = at[q + 1], ds = right[q], dt = right[q + 1];
    /* The distance changes by no more than this from pixel to pixel. Further in than "deep" the pane is opaque and has no line,
     * further out than "far" there is nothing. */
    const float wide = g->computed ? 1.0f : (float)g->field.w, high = g->computed ? 1.0f : (float)g->field.h;
    const float reach = (__builtin_fabsf(ds) + __builtin_fabsf(down[q])) * wide +
                        (__builtin_fabsf(dt) + __builtin_fabsf(down[q + 1])) * high;
    const float end = g->line[5] + g->line[2], bent = g->bend != 0.0f ? 1.0f / g->slope : 0.0f;
    const float deep = -(end > bent ? end : bent) - 0.5f * reach;
    const float flat = -(end > 0.0f ? end : 0.0f) - 0.5f * reach; /* further in than this it is opaque and has no line, but may be bent */
    const float far = (g->line[5] < 0.0f ? -g->line[5] : 0.0f) + 0.5f * reach;
    const int level = dv == 0.0f;
    const __fp16 *field = NULL; /* this row of the shape's picture */
    if (!g->computed && dt == 0.0f) {
        const int k = (int)rv_floorf(t * (float)g->field.h);
        if (k >= 0 && k < g->field.h && (size_t)(k + 1) * g->field.pitch <= g->field.len)
            field = (const __fp16 *)(const void *)(g->field.base + (size_t)k * g->field.pitch);
    }
    if (R->blendOn && !rv_source_over(R)) { /* then an opaque pixel isn't just written */
        for (int i = 0; i < n; ++i)
            rv_glass_edge(R, g, row, x + i, y, u + du * (float)i, v + dv * (float)i, s + ds * (float)i,
                          t + dt * (float)i, right + q, down + q, -1e9f);
        return;
    }
    static const float none[2] = {0.0f, 0.0f};
    for (int i = 0; i < n;) {
        if (bent > 0.0f && level) { /* along a straight side all pixels of a row are bent alike */
            float sd[4], in[2];
            rv_glass_shape(g, s + ds * (float)i, t, sd);
            const int same = sd[0] < flat && sd[0] >= deep && sd[3] >= 1.0f
                                 ? rv_glass_alike(g, s + ds * (float)i, t, ds, dt, n - i)
                                 : 0;
            if (same > 7) {
                rv_glass_further(g, sd, in);
                rv_pane_middle_row(R, g, row, x + i, same, y, u + du * (float)i, v, du, in);
                i += same;
                continue;
            }
        }
        /* how many pixels from here on are deep inside */
        int run = 0, out = 0;
        if (g->computed && dt == 0.0f && ds != 0.0f) {
            /* a circle within the corner, beginning a little before it, is a safe border */
            const float round = g->round, over = __builtin_fabsf(t) - (g->shape[1] - round);
            float half = g->shape[0] + deep;
            if (__builtin_fabsf(t) > g->shape[1] + deep)
                half = -1.0f;
            else if (over > 0.0f) {
                const float r = round + deep;
                half = over < r ? g->shape[0] - round + __builtin_sqrtf(r * r - over * over) : -1.0f;
            }
            const float here = s + ds * (float)i;
            if (half > 0.0f && here > -half && here < half) {
                run = (int)(((ds > 0.0f ? half : -half) - here) / ds);
                if (run > n - i) run = n - i;
            }
        } else {
            float sd[4];
            if (field) { /* the nearest value is less than one step wrong */
                const float place = s * (float)g->field.w, change = ds * (float)g->field.w;
                while (i + run < n) {
                    const int k = (int)(place + change * (float)(i + run));
                    if (k < 0 || k >= g->field.w || !((float)field[4 * k] < deep - reach) ||
                        field[4 * k + 3] < 1)
                        break;
                    ++run;
                }
            }
            for (; i + run < n && !run; ++run) {
                rv_glass_shape(g, s + ds * (float)(i + run), t + dt * (float)(i + run), sd);
                if (!(sd[0] < deep) || sd[3] < 1.0f) {
                    out = sd[0] > far || sd[3] <= 0.0f;
                    break;
                }
            }
        }
        if (run > 0) {
            if (level)
                rv_pane_middle_row(R, g, row, x + i, run, y, u + du * (float)i, v, du, none);
            else
                for (int k = i; k < i + run; ++k)
                    rv_glass_write(R, g, row, x + k, y,
                                   rv_glass_color(g, rv_glass_blurred(g, u + du * (float)k, v + dv * (float)k, 0.0f, 0.0f)));
            i += run;
        } else {
            if (!out)
                rv_glass_edge(R, g, row, x + i, y, u + du * (float)i, v + dv * (float)i, s + ds * (float)i,
                              t + dt * (float)i, right + q, down + q, flat);
            ++i;
        }
    }
}

/* The passes "variable_blur_downsample_frag_lph" and "variable_blur_clamp_downsample_frag_lph" (R->blurName), which come before
 * a pane is drawn: each level is a blur of the one before. 13 samples of a bell curve: the pixel's place, and 1.96 texels away
 * to the four sides, to the four corners, and twice as far to the four sides. u, v: the place in R->t0, 0 to 1; R->t0 is the level
 * that is read. R->blurBytes, floats: [0] which level that is, [1] and [2] a texel's width and height, and for "clamp" [4..7]
 * left, top, right and bottom of where samples may be. Outside of the picture there is nothing, whatever the sampler says.
 * Found from a picture that is black but for one texel, with the samples moved apart by [1] and [2]: the weights are 1, q, q^2 and
 * q^4 with q = 0.8551; their sums per column were .39844, .24445 and .05634, here they are .39852, .24436 and .05638.
 * The result is premultiplied BGRA (rv_pack_f4). */
static uint32_t rv_glass_level_pixel(const RvRaster *R, float u, float v) {
    static const struct {
        signed char x, y;
        float weight;
    } taps[13] = {{0, 0, 0.105436f},   {1, 0, 0.090162f}, {-1, 0, 0.090162f}, {0, 1, 0.090162f},
                  {0, -1, 0.090162f},  {1, 1, 0.077100f}, {-1, 1, 0.077100f}, {1, -1, 0.077100f},
                  {-1, -1, 0.077100f}, {2, 0, 0.056379f}, {-2, 0, 0.056379f}, {0, 2, 0.056379f},
                  {0, -2, 0.056379f}};
    float k[8];
    if (!R->blurBytes || R->blurLength < sizeof(k) || !R->t0.base) return 0u;
    memcpy(k, R->blurBytes, sizeof(k));
    const int held = R->blurName && !strncmp(R->blurName, "variable_blur_clamp_", 20);
    const RvGlassLevel level = {R->t0.base, R->t0.pitch, R->t0.w, R->t0.h};
    float32x4_t sum = vdupq_n_f32(0.0f);
    for (int i = 0; i < 13; ++i) {
        float x = u + 1.9604f * k[1] * (float)taps[i].x, y = v + 1.9604f * k[2] * (float)taps[i].y;
        if (held) x = rv_clampf(x, k[4], k[6]), y = rv_clampf(y, k[5], k[7]);
        sum = vfmaq_n_f32(sum, rv_glass_bilinear_or_none(R->t0.pf, &level, x, y), taps[i].weight);
    }
    return rv_pack_f4(vgetq_lane_f32(sum, 2), vgetq_lane_f32(sum, 1), vgetq_lane_f32(sum, 0),
                      vgetq_lane_f32(sum, 3));
}
