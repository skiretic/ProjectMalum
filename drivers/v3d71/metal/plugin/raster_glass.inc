// SPDX-License-Identifier: MIT
/* CPU rasteriser: glass, for a desktop without a GPU.
 * Part of MalumV3DMetal.m, which is compiled as a whole. */
/* QuartzCore makes a small copy of what is behind a pane, blurs it step by step into the levels of one texture, and draws
 * the pane with one fragment function, "glass_background_*". Everything in there depends on the distance from the pane's
 * edge, negative inside: near the edge the picture behind is bent and less blurred, a thin line of light lies on it, and
 * outside there is the shadow. Deeper than all of that a pixel is only the blurred copy, mixed with its own colors after a
 * matrix. Most pixels are there, so rows of them are drawn together (rv_glass_inside); the distance itself says how many
 * follow. The names' letters: c light, ring and second blur, r bending, e bleeding edges and colored fringes. The last
 * ones are not drawn here; no pane of the desktop has them so far. */

enum { RV_GLASS_LEVELS = 12, RV_GLASS_WIDE = 1024 };
enum {
    RV_GLASS_DRAWN = 1 /* the shape comes from numbers, not from a texture */,
    RV_GLASS_C = 2,
    RV_GLASS_R = 4
};

typedef struct {
    const uint8_t *base;
    size_t pitch;
    int w, h;
} RvGlassLevel;

typedef struct RvGlass {
    int parts; /* RV_GLASS_* */
    RvGlassLevel level[RV_GLASS_LEVELS];
    int levels, half, swap; /* RGBA16F, or 8 bits in the order BGRA */
    int mode; /* of a drawn shape: < 0 none, < 4 rectangle, 4 continuous corners, > 4 a radius for each */
    float shape[12];    /* as image_arg of rv_sdf_image */
    float corner[4][3]; /* mode > 4, for +x +y, -x +y, +x -y, -x -y: straightness for x and y, radius */
    float turn[4];      /* from the direction of the edge to a step in the copy */
    float
        bend[2]
            [2]; /* how far, and 1 / the depth at which it ends; the second is mixed in between from and to */
    float bendFrom, bendTo, bendPart;
    float blur, blurPart[4],
        blurAt[4]; /* the radius: part 0 less each other part, which come in from At[i] to At[i + 1] */
    float shadowMove[2], shadowScale, shadowPart, shadow[4];
    float32x4_t face[4]; /* the matrix by columns */
    float facePart, luma;
    float tonePart, toneAt, toneSlope, white;
    float ringMove[2], ringWidth, ringScale, ringPart, ringMask;
    float lightTo[2], lightDepth, lightSpread, lightAmount, lightMove, lightBias;
    int lightStroke, lightSolid, lightLimit;
    float fillLod, fillLight, fillDark, fillAll; /* the second blur */
    float limit, edr;
    int hue, fill;
    float deep, far; /* nothing changes any more at distances below, and nothing is drawn above */
    float step;      /* the distance changes by at most this from pixel to pixel */
    float deepLod;
    float32x4_t deepScale;
} RvGlass;

/* From a function's name: glass_background_[sdf_]{minimal,c,r,e,cr,ce,re,all}_lph */
static int rv_glass_parts(const char *name) {
    int parts = 0;
    name += sizeof("glass_background_") - 1;
    if (!strncmp(name, "sdf_", 4)) {
        parts = RV_GLASS_DRAWN;
        name += 4;
    }
    if (!strncmp(name, "minimal", 7)) return parts;
    if (!strncmp(name, "all", 3)) return parts | RV_GLASS_C | RV_GLASS_R;
    for (; *name && *name != '_'; ++name)
        parts |= *name == 'c' ? RV_GLASS_C : *name == 'r' ? RV_GLASS_R : 0;
    return parts;
}

static inline float32x4_t rv_glass_mix(float32x4_t a, float32x4_t b, float t) {
    return vfmaq_n_f32(a, vsubq_f32(b, a), t);
}
/* From 1 to 0 around x = 0, the edge of something blurred: the polynomial of rv_rr_gaussian */
static inline float rv_glass_soft(float x) {
    const float e = rv_satf(x * 0.25f + 0.5f) * 4.0f - 2.0f, e2 = e * e;
    return (((0.0029545f * e2 - 0.0344543f) * e2 + 0.1682129f) * e2 - 0.5605469f) * e + 0.5f;
}
/* A round bevel: the whole amount at the edge, nothing at its depth */
static inline float rv_glass_bevel(float d, const float bend[2]) {
    const float s = rv_satf(-d * bend[1]);
    return bend[0] * (1.0f - rv_satf(__builtin_sqrtf((2.0f - s) * s)));
}
static inline float rv_glass_lod(float radius) {
    if (radius < 2.0f) radius = radius * 0.5f + 1.0f;
    const float lod = __builtin_log2f(radius);
    return lod > 0.0f ? lod : 0.0f;
}
static inline float rv_glass_blur(const RvGlass *g, float d) {
    float part = g->blurPart[0];
    for (int i = 0; i < 3; ++i) {
        if (g->blurPart[i + 1] == 0.0f) continue;
        const float wide = g->blurAt[i + 1] - g->blurAt[i];
        part -= g->blurPart[i + 1] * (wide != 0.0f ? rv_satf((d - g->blurAt[i]) / wide) : d >= g->blurAt[i]);
    }
    return rv_glass_lod(g->blur * part);
}

/* A texel of the copy as (r, g, b, a), and the filtered place; the edge goes on outside */
static inline float32x4_t rv_glass_texel(const RvGlass *g, const RvGlassLevel *l, int x, int y) {
    const uint8_t *p = l->base + (size_t)y * l->pitch + (size_t)x * (g->half ? 8u : 4u);
    if (g->half) return vcvt_f32_f16(vreinterpret_f16_u8(vld1_u8(p)));
    uint32_t c;
    memcpy(&c, p, 4);
    if (g->swap) c = malum_swap_rb(c);
    return vmulq_n_f32(vcvtq_f32_u32(vmovl_u16(vget_low_u16(vmovl_u8(vreinterpret_u8_u32(vdup_n_u32(c)))))),
                       1.0f / 255.0f);
}
static inline float rv_glass_place(float u, int size) {
    const float s = u * (float)size - 0.5f, last = (float)(size - 1);
    return s > 0.0f ? (s < last ? s : last) : 0.0f;
}
static inline float32x4_t rv_glass_read(const RvGlass *g, int level, float u, float v) {
    const RvGlassLevel *l = &g->level[level];
    const float s = rv_glass_place(u, l->w), t = rv_glass_place(v, l->h);
    const int x = (int)s, y = (int)t, x1 = x + 1 < l->w ? x + 1 : x, y1 = y + 1 < l->h ? y + 1 : y;
    const float fx = s - (float)x;
    return rv_glass_mix(rv_glass_mix(rv_glass_texel(g, l, x, y), rv_glass_texel(g, l, x1, y), fx),
                        rv_glass_mix(rv_glass_texel(g, l, x, y1), rv_glass_texel(g, l, x1, y1), fx),
                        t - (float)y);
}
static float32x4_t rv_glass_sample(const RvGlass *g, float u, float v, float lod) {
    const float last = (float)(g->levels - 1);
    if (!(lod < last)) return rv_glass_read(g, g->levels - 1, u, v);
    const int level = (int)lod;
    const float32x4_t c = rv_glass_read(g, level, u, v);
    return lod > (float)level ? rv_glass_mix(c, rv_glass_read(g, level + 1, u, v), lod - (float)level) : c;
}
/* The color without its alpha, with alpha 1 */
static inline float32x4_t rv_glass_solid(float32x4_t c) {
    const float a = vgetq_lane_f32(c, 3);
    return vsetq_lane_f32(1.0f, a == 1.0f ? c : vmulq_n_f32(c, 1.0f / (a > 1e-4f ? a : 1e-4f)), 3);
}
/* The pane's matrix; it is weaker on bright colors if luma says so. c has alpha 1. */
static inline float32x4_t rv_glass_face(const RvGlass *g, float32x4_t c) {
    if (g->luma > 0.0f) {
        const float y = 0.212646f * vgetq_lane_f32(c, 0) + 0.715332f * vgetq_lane_f32(c, 1) +
                        0.0722046f * vgetq_lane_f32(c, 2);
        const float s = rv_satf(1.0f - y * g->luma);
        c = rv_glass_mix(vdupq_n_f32(s * y), vmulq_n_f32(c, s), 1.0f + 0.300049f * (1.0f - s));
    }
    return vfmaq_laneq_f32(vfmaq_laneq_f32(vfmaq_laneq_f32(g->face[3], g->face[0], c, 0), g->face[1], c, 1),
                           g->face[2], c, 2);
}
/* Darker and brighter parts of a wider blur, f */
static inline float32x4_t rv_glass_filled(const RvGlass *g, float32x4_t c, float32x4_t f) {
    float32x4_t x = vmulq_n_f32(c, 1.0f - g->fillDark - g->fillLight);
    x = vfmaq_n_f32(x, vminq_f32(c, f), g->fillDark);
    x = vfmaq_n_f32(x, vmaxq_f32(c, f), g->fillLight);
    return rv_glass_mix(x, f, g->fillAll);
}
static float32x4_t rv_glass_fill(const RvGlass *g, float32x4_t c, float u, float v) {
    const float du = g->fillLod * 0.25f / (float)g->level[0].w,
                dv = g->fillLod * 0.25f / (float)g->level[0].h;
    const float32x4_t f =
        rv_glass_solid(vmulq_n_f32(vaddq_f32(rv_glass_sample(g, u + du, v + dv, g->fillLod),
                                             rv_glass_sample(g, u - du, v - dv, g->fillLod)),
                                   0.5f));
    return rv_glass_filled(g, c, f);
}
/* No color above the limit; c is multiplied by its alpha */
static float32x4_t rv_glass_limit(const RvGlass *g, float32x4_t c) {
    const float a = vgetq_lane_f32(c, 3);
    float32x4_t x = vmulq_n_f32(c, 1.0f / (a > 1e-4f ? a : 1e-4f));
    if (g->hue) {
        const float most = vmaxvq_f32(vsetq_lane_f32(vgetq_lane_f32(x, 0), x, 3));
        if (most > g->limit) x = vmulq_n_f32(x, g->limit / most);
    } else {
        x = vmaxq_f32(vdupq_n_f32(-0.75f), vminq_f32(x, vdupq_n_f32(g->limit)));
    }
    return vsetq_lane_f32(a, vmulq_n_f32(x, a), 3);
}

/* o: the distance, the direction outwards, and whether there is a shape at all. shifted: for the shadow and the ring */
static void rv_glass_field(const RvRaster *R, const RvGlass *g, float u, float v, int shifted, float o[4]) {
    if (!(g->parts & RV_GLASS_DRAWN)) {
        if (R->t1.pf == 115u) {
            rv_sample_h4(&R->t1, u, v, o);
            return;
        }
        const uint32_t c = rv_sample(&R->t1, u, v);
        for (int k = 0; k < 4; ++k)
            o[k] = (float)(c >> (k < 3 ? 16 - 8 * k : 24) & 255u) * (1.0f / 255.0f);
        return;
    }
    if (g->mode < 0 && !shifted) {
        o[0] = o[1] = o[2] = o[3] = 0.0f;
        return;
    }
    const int mode = shifted ? (g->mode < 0 ? -g->mode : g->mode) | 4 : g->mode;
    if (mode <= 4) {
        rv_sdf_image(mode < 4 ? RV_IN_RSD : RV_IN_SCD, u, v, g->shape, o);
        return;
    }
    /* the corner that is nearest counts */
    float most[3] = {-1e30f, 0.0f, 0.0f};
    for (int k = 0; k < 4; ++k) {
        const float sx = k & 1 ? -1.0f : 1.0f, sy = k & 2 ? -1.0f : 1.0f;
        float r[3];
        rv_supercircle_sdf(sx * u, sy * v, g->shape, g->corner[k], r);
        if (r[0] <= most[0]) continue;
        most[0] = r[0];
        most[1] = sx * r[1];
        most[2] = sy * r[2];
    }
    rv_sdf_direction(u, v, g->shape, most + 1, o + 1);
    o[0] = most[0];
    o[3] = 1.0f;
}

/* How much light lies on a pixel: a line along the edge where it faces the light or looks away from it */
static float rv_glass_light(const RvGlass *g, const float f[4], float fw, float cover) {
    const float e = f[0] + g->lightMove, depth = g->lightDepth;
    if (f[3] == 0.0f || e >= 0.5f * fw || (g->lightStroke ? cover >= 1.0f : depth + 0.5f * fw <= -e))
        return 0.0f;
    float k = rv_satf(0.5f - e / fw) * f[3];
    if (g->lightStroke) {
        k *= 1.0f - cover;
    } else {
        const float left = 1.0f - rv_satf(-e / depth);
        k *= ((left > 0.0f ? 0.25f : 0.0f) + 0.75f * left) * rv_satf((e + depth) / fw + 0.5f);
    }
    const float to = g->lightTo[0] * f[1] + g->lightTo[1] * f[2];
    const float rest = 1.0f - g->lightSpread;
    float sum = 0.0f;
    for (int side = 0; side < 2; ++side) {
        const float h = k * rv_satf(((side ? -to : to) - g->lightSpread) / (rest > 1e-4f ? rest : 1e-4f));
        const float d = 1.0f + g->lightAmount * (1.0f - h);
        sum += h / (d > 1e-4f ? d : 1e-4f);
    }
    return sum;
}

/* One pixel near the edge, multiplied by its alpha. f: the field here, fw: its change to the next pixels, at: the place in
 * the field and in the copy. 0: nothing is drawn. */
static int rv_glass_pixel(const RvRaster *R, const RvGlass *g, const float f[4], float fw, const float at[4],
                          float32x4_t *to) {
    if (fw < 1e-4f) fw = 1e-4f;
    const float d = f[0], u = at[2], v = at[3];
    const float cover = rv_satf(0.5f - d / fw) * f[3];
    const float light = g->lightDepth > 0.0f ? rv_glass_light(g, f, fw, cover) : 0.0f;
    float ring = 0.0f;
    if (g->ringPart > 0.0f && (cover > 0.0f || g->ringMask < 1.0f)) {
        float s[4];
        rv_glass_field(R, g, at[0] + g->ringMove[0], at[1] + g->ringMove[1], 1, s);
        const float x = s[0] * g->ringScale * 0.707032f, wide = g->ringWidth * g->ringScale * 0.707032f;
        ring = g->ringPart * s[3] * rv_satf(rv_glass_soft(x) - rv_glass_soft(x + wide)) *
               (1.0f + (cover - 1.0f) * g->ringMask);
    }
    float32x4_t c = vdupq_n_f32(0.0f);
    if (cover < 1.0f) {
        float s[4];
        rv_glass_field(R, g, at[0] + g->shadowMove[0], at[1] + g->shadowMove[1], 1, s);
        const float a = rv_glass_soft(s[0] * g->shadowScale) * s[3] * g->shadowPart;
        if (cover == 0.0f && a < 1e-4f && light < 1e-4f && ring < 1e-4f) return 0;
        c = vmulq_n_f32(vld1q_f32(g->shadow), a);
    }
    if (cover > 0.0f) {
        const float mu = g->turn[0] * f[1] + g->turn[1] * f[2], mv = g->turn[2] * f[1] + g->turn[3] * f[2];
        const float move = g->parts & RV_GLASS_R ? rv_glass_bevel(d, g->bend[0]) : 0.0f;
        float32x4_t x =
            rv_glass_solid(rv_glass_sample(g, u + move * mu, v + move * mv, rv_glass_blur(g, d + move)));
        if (g->fill) x = rv_glass_fill(g, x, u, v);
        if (g->bendPart > 0.0f) {
            const float more = rv_glass_bevel(d, g->bend[1]), wide = g->bendTo - g->bendFrom;
            const float part =
                g->bendPart * (wide != 0.0f ? rv_satf((d - g->bendFrom) / wide) : d >= g->bendFrom);
            if (part > 0.0f)
                x = rv_glass_mix(
                    x, rv_glass_sample(g, u + more * mu, v + more * mv, rv_glass_blur(g, d + more)), part);
        }
        if (g->facePart > 0.0f)
            x = vsetq_lane_f32(vgetq_lane_f32(x, 3), rv_glass_mix(x, rv_glass_face(g, x), g->facePart), 3);
        c = rv_glass_mix(c, x, cover);
    }
    if (ring > 0.0f) {
        c = vmulq_n_f32(c, 1.0f - ring);
        c = vsetq_lane_f32(vgetq_lane_f32(c, 3) + ring, c, 3);
    }
    if (light > 1e-4f) {
        const float a = vgetq_lane_f32(c, 3), more = g->lightSolid ? a + (1.0f - a) * light : a;
        float32x4_t behind = vdupq_n_f32(0.0f);
        if (a < 1.0f) {
            behind = rv_glass_solid(rv_glass_sample(g, u, v, 0.0f));
            float32x4_t x = behind;
            if (g->facePart > 0.0f) {
                float32x4_t y = rv_glass_face(g, x);
                if (g->lightLimit) y = g->lightBias < 0.0f ? vminq_f32(y, x) : vmaxq_f32(y, x);
                x = rv_glass_mix(x, y, g->facePart * light);
            }
            c = vfmaq_n_f32(c, x, 1.0f - a);
        }
        const float32x4_t gain =
            vfmaq_n_f32(vdupq_n_f32(1.0f), vfmaq_n_f32(vdupq_n_f32(3.0f), c, -2.0f), g->lightBias * light);
        c = vsetq_lane_f32(more, vfmaq_n_f32(vmulq_f32(c, gain), behind, more - 1.0f), 3);
    }
    if (g->tonePart > 0.0f) {
        const float part = g->tonePart * (1.0f - rv_satf((d - g->toneAt) * g->toneSlope));
        const float a = vgetq_lane_f32(c, 3), whole = rv_satf(a);
        c = rv_glass_mix(
            c, vsetq_lane_f32(whole, vmulq_n_f32(c, g->white * whole / (a > 1e-4f ? a : 1e-4f)), 3), part);
    }
    if (g->limit > 0.0f) c = rv_glass_limit(g, c);
    *to = vsetq_lane_f32(vgetq_lane_f32(c, 3), vmulq_n_f32(c, g->edr), 3);
    return 1;
}

static inline void rv_glass_put(const RvRaster *R, uint8_t *row, int x, int y, float32x4_t c) {
    if (R->dstPf == 115u && !R->dstAlpha && R->wmask == 15u) {
        uint8_t *p = row + (size_t)x * 8u;
        const float32x4_t d = vcvt_f32_f16(vreinterpret_f16_u8(vld1_u8(p)));
        vst1_u8(p, vreinterpret_u8_f16(vcvt_f16_f32(vfmaq_n_f32(c, d, 1.0f - vgetq_lane_f32(c, 3)))));
        return;
    }
    const uint32_t before = rv_dst_read(R, row, x, y);
    const uint32_t s =
        rv_pack_f4(vgetq_lane_f32(c, 2), vgetq_lane_f32(c, 1), vgetq_lane_f32(c, 0), vgetq_lane_f32(c, 3));
    rv_dst_write(R, row, x, y, rv_apply_wmask(R->wmask, rv_blend(R, s, before), before));
}

/* A row of places in the copy, with the same blur: texels filtered down the picture first, then across for each pixel */
typedef struct {
    int whole, both; /* 0: place by place (rv_glass_sample) */
    float from[2], step[2], part, least;
    float u, v, du, dv, lod;
    float32x4_t lines[2][RV_GLASS_WIDE];
} RvGlassRow;

static void rv_glass_row_from(const RvGlass *g, RvGlassRow *r, int n, float u, float v, float du, float dv,
                              float lod) {
    const float last = (float)(g->levels - 1);
    r->u = u, r->v = v, r->du = du, r->dv = dv, r->lod = lod;
    if (lod > last) lod = last;
    const int level = (int)lod;
    r->both = lod > (float)level;
    r->part = lod - (float)level;
    r->whole = dv == 0.0f && n > 3;
    float32x4_t least = vdupq_n_f32(1.0f);
    for (int k = 0; k <= r->both && r->whole; ++k) {
        const RvGlassLevel *l = &g->level[level + k];
        const float wide = du * (float)l->w, a = u * (float)l->w - 0.5f, b = a + wide * (float)(n - 1);
        const float low = a < b ? a : b, high = a < b ? b : a;
        /* one texel more on both sides: the edge goes on, so a pixel there is filtered like any other */
        const int x0 = low < 0.0f ? -1 : (int)low,
                  x1 = (high < 0.0f ? -1 : (int)high) + 2; /* and one for rounding */
        r->whole = low >= -1.0f && x1 <= l->w + 1 && x1 - x0 < RV_GLASS_WIDE;
        if (!r->whole) break;
        const float t = rv_glass_place(v, l->h);
        const int y = (int)t, y1 = y + 1 < l->h ? y + 1 : y;
        for (int x = x0; x <= x1; ++x) {
            const int at = x < 0 ? 0 : x < l->w ? x : l->w - 1;
            const float32x4_t c =
                rv_glass_mix(rv_glass_texel(g, l, at, y), rv_glass_texel(g, l, at, y1), t - (float)y);
            r->lines[k][x - x0] = c;
            least = vminq_f32(least, c);
        }
        r->from[k] = a - (float)x0;
        r->step[k] = wide;
    }
    r->least = r->whole ? vgetq_lane_f32(least, 3) : 0.0f;
}
static inline float32x4_t rv_glass_line(const RvGlassRow *r, int k, float i) {
    const float s = r->from[k] + r->step[k] * i;
    const int at = s > 0.0f ? (int)s : 0;
    return rv_glass_mix(r->lines[k][at], r->lines[k][at + 1], s - (float)at);
}
static inline float32x4_t rv_glass_row_at(const RvGlass *g, const RvGlassRow *r, float i) {
    if (!r->whole) return rv_glass_sample(g, r->u + r->du * i, r->v + r->dv * i, r->lod);
    const float32x4_t c = rv_glass_line(r, 0, i);
    return r->both ? rv_glass_mix(c, rv_glass_line(r, 1, i), r->part) : c;
}
/* n pixels so deep inside that only the place in the copy changes */
static void rv_glass_inside(const RvRaster *R, const RvGlass *g, uint8_t *row, int x, int n, int y, float u,
                            float v, float du, float dv) {
    RvGlassRow rows[3];
    const int count = g->fill ? 3 : 1;
    const float fu = g->fillLod * 0.25f / (float)g->level[0].w,
                fv = g->fillLod * 0.25f / (float)g->level[0].h;
    const int first = !g->fill || g->fillAll != 1.0f; /* otherwise the wider blur is all there is to see */
    rows[0].least = 1.0f;
    if (first) rv_glass_row_from(g, &rows[0], n, u, v, du, dv, g->deepLod);
    if (count > 1) {
        rv_glass_row_from(g, &rows[1], n, u + fu, v + fv, du, dv, g->fillLod);
        rv_glass_row_from(g, &rows[2], n, u - fu, v - fv, du, dv, g->fillLod);
    }
    const int solid = rows[0].least > 0.999f,
              solidFill = count > 1 && rows[1].least > 0.999f && rows[2].least > 0.999f;
    const int direct = R->dstPf == 115u && !R->dstAlpha && R->wmask == 15u;
    const int bytes = (R->dstPf == 80u || R->dstPf == 81u) && R->wmask == 15u;
    const float32x4_t limit = vdupq_n_f32(g->limit > 0.0f && !g->hue ? g->limit : 65504.0f);
    for (int i = 0; i < n; ++i) {
        const float fi = (float)i;
        float32x4_t c = vdupq_n_f32(0.0f);
        if (first) {
            c = rv_glass_row_at(g, &rows[0], fi);
            c = solid ? vsetq_lane_f32(1.0f, c, 3) : rv_glass_solid(c);
        }
        if (count > 1) {
            float32x4_t f = vmulq_n_f32(
                vaddq_f32(rv_glass_row_at(g, &rows[1], fi), rv_glass_row_at(g, &rows[2], fi)), 0.5f);
            f = solidFill ? vsetq_lane_f32(1.0f, f, 3) : rv_glass_solid(f);
            c = first ? rv_glass_filled(g, c, f) : f;
        }
        if (g->facePart > 0.0f) c = rv_glass_mix(c, rv_glass_face(g, c), g->facePart);
        c = vminq_f32(vmulq_f32(c, g->deepScale), limit);
        if (g->hue && g->limit > 0.0f) c = rv_glass_limit(g, c);
        c = vsetq_lane_f32(1.0f, vmulq_n_f32(c, g->edr), 3);
        if (direct) {
            vst1_u8(row + (size_t)(x + i) * 8u, vreinterpret_u8_f16(vcvt_f16_f32(c)));
        } else if (bytes) {
            const uint16x4_t b =
                vmovn_u32(vcvtaq_u32_f32(vminq_f32(vmulq_n_f32(c, 255.0f), vdupq_n_f32(255.0f))));
            ((uint32_t *)row)[x + i] =
                malum_swap_rb(vget_lane_u32(vreinterpret_u32_u8(vmovn_u16(vcombine_u16(b, b))), 0));
        } else {
            rv_glass_put(R, row, x + i, y, c);
        }
    }
}

/* n pixels of row y from x on. at: the place in the field and in the copy; dx, dy: its change to the right and down */
static void rv_glass_row(const RvRaster *R, uint8_t *row, int x, int n, int y, const float at[4],
                         const float dx[4], const float dy[4]) {
    const RvGlass *g = R->glass;
    const float up = y & 1 ? -1.0f : 1.0f; /* Metal's fwidth compares within squares of 2 x 2 pixels */
    float next[4], f[4] = {0};
    for (int i = 0, there = 0, known = -2; i < n;) {
        float p[4], q[4];
        for (int k = 0; k < 4; ++k)
            p[k] = at[k] + dx[k] * (float)i;
        const float before = f[0];
        if (there)
            memcpy(f, next, sizeof(f));
        else
            rv_glass_field(R, g, p[0], p[1], 0, f);
        there = 0;
        const int inside = f[0] <= g->deep && f[3] > 0.999f;
        if (inside || (f[0] >= g->far && (g->parts & RV_GLASS_DRAWN))) {
            const float room = (inside ? g->deep - f[0] : f[0] - g->far) / g->step;
            int run = room < (float)(n - i - 1) ? 1 + (int)room : n - i;
            if (inside && (g->parts & RV_GLASS_DRAWN) && run < n - i) {
                /* all shapes bulge outwards: between two pixels that are deep inside there are only others */
                int beyond = n - i;
                for (int tries = 0; tries < 6 && run < beyond; ++tries) {
                    const int to = tries ? (run + beyond) / 2 : beyond - 1;
                    rv_glass_field(R, g, p[0] + dx[0] * (float)to, p[1] + dx[1] * (float)to, 0, q);
                    if (q[0] <= g->deep && q[3] > 0.999f)
                        run = to + 1;
                    else
                        beyond = to;
                }
            }
            if (inside) rv_glass_inside(R, g, row, x + i, run, y, p[2], p[3], dx[2], dx[3]);
            i += run;
            continue;
        }
        float side;
        if ((x + i) & 1) {
            if (known == i - 1)
                side = before;
            else {
                rv_glass_field(R, g, p[0] - dx[0], p[1] - dx[1], 0, q);
                side = q[0];
            }
        } else {
            rv_glass_field(R, g, p[0] + dx[0], p[1] + dx[1], 0, next);
            side = next[0];
            there = 1;
        }
        known = i;
        rv_glass_field(R, g, p[0] + up * dy[0], p[1] + up * dy[1], 0, q);
        const float fw = __builtin_fabsf(side - f[0]) + __builtin_fabsf(q[0] - f[0]);
        float32x4_t c;
        if (rv_glass_pixel(R, g, f, fw, p, &c)) rv_glass_put(R, row, x + i, y, c);
        ++i;
    }
}

static inline float rv_glass_half(const uint8_t *from, size_t at) {
    uint16_t h;
    memcpy(&h, from + at, 2);
    return rv_half_to_float(h);
}
static inline float rv_glass_float(const uint8_t *from, size_t at) {
    float f;
    memcpy(&f, from + at, 4);
    return f;
}
/* The numbers of QuartzCore's GlassBackgroundUniforms (240 bytes; a drawn shape comes before them) and the 28 bytes at
 * fragment buffer 9. step: how much the coordinates of the field change from pixel to pixel, at most. */
static int rv_glass_setup(RvGlass *g, const uint8_t *u, size_t length, const uint8_t *more, size_t moreLength,
                          float edr, float step) {
    if (g->parts & RV_GLASS_DRAWN) {
        if (!u || length < 288) return 0;
        for (int k = 0; k < 12; ++k)
            g->shape[k] = rv_glass_float(u, 4u * (size_t)k);
        const float *const r = g->shape + 8;
        g->mode = g->shape[2] > -16.0f && g->shape[2] < 16.0f ? (int)g->shape[2] : -1;
        /* a radius below zero has continuous corners, which get rounder as the side gets too short for them */
        const float mean[4] = {0.5f * (r[0] + r[1]), 0.5f * (r[0] + r[3]), 0.5f * (r[3] + r[2]),
                               0.5f * (r[1] + r[2])};
        float straight[4];
        for (int k = 0; k < 4; ++k)
            straight[k] =
                mean[k] < 0.0f ? rv_satf((g->shape[k & 1] / mean[k] + 1.528665f) * 1.891559f) : 1.0f;
        static const uint8_t pick[4][3] = {{0, 3, 1}, {0, 1, 0}, {2, 3, 2}, {2, 1, 3}};
        for (int k = 0; k < 4; ++k) {
            g->corner[k][0] = straight[pick[k][0]];
            g->corner[k][1] = straight[pick[k][1]];
            g->corner[k][2] = r[pick[k][2]];
        }
        u += 48;
        length -= 48;
    }
    if (!u || length < 240 || g->levels < 1) return 0;
    const int c = (g->parts & RV_GLASS_C) != 0 && more && moreLength >= 25, r = (g->parts & RV_GLASS_R) != 0;
#define H(AT) rv_glass_half(u, AT)
#define F(AT) rv_glass_float(u, AT)
    for (int k = 0; k < 4; ++k) {
        g->turn[k] = F(4u * (size_t)k);
        g->blurPart[k] = k == 0 || r ? H(160u + 2u * (size_t)k) : 0.0f;
        g->blurAt[k] = H(168u + 2u * (size_t)k);
        g->shadow[k] = k < 3 ? H(134u + 8u * (size_t)k) : F(156);
        const float column[4] = {H(80u + 2u * (size_t)k), H(88u + 2u * (size_t)k), H(96u + 2u * (size_t)k),
                                 k == 3 ? 1.0f : 0.0f};
        g->face[k] = vld1q_f32(column);
        g->bend[k >> 1][k & 1] = F(16u + 4u * (size_t)k);
    }
    g->bendFrom = F(32), g->bendTo = F(36), g->bendPart = r ? H(192) : 0.0f;
    g->blur = F(40);
    g->shadowMove[0] = F(64), g->shadowMove[1] = F(68), g->shadowScale = F(76), g->shadowPart = H(190);
    g->facePart = H(182);
    g->tonePart = H(194), g->toneAt = H(196), g->toneSlope = H(198);
    if (c) {
        g->ringMove[0] = H(200), g->ringMove[1] = H(202), g->ringWidth = H(204);
        g->ringScale = 1.0f / (H(206) > 1e-4f ? H(206) : 1e-4f), g->ringPart = H(208), g->ringMask = H(210);
        g->lightTo[0] = H(212), g->lightTo[1] = H(214), g->lightDepth = H(216), g->lightSpread = H(218);
        g->lightAmount = H(220), g->lightMove = H(222), g->lightBias = H(224);
        g->fillLod = rv_glass_lod(H(226)), g->fillLight = H(228), g->fillDark = H(230), g->fillAll = H(232);
        g->fill = more[21] != 0 && (g->fillLight != 0.0f || g->fillDark != 0.0f || g->fillAll != 0.0f),
        g->lightStroke = more[22] != 0, g->lightSolid = more[23] != 0;
        g->lightLimit = more[24] != 0;
    }
#undef H
#undef F
    g->white = 1.0f;
    if (more && moreLength >= 21) {
        g->white = rv_glass_float(more, 8), g->limit = rv_glass_float(more, 12),
        g->luma = rv_glass_float(more, 16);
        g->hue = more[20] != 0;
    }
    g->edr = edr;
    if (!(g->blur >= 0.0f) || !rv_isfinite(g->blur)) return 0;
    if (g->shadowScale != g->shadowScale) g->shadowPart = 0.0f;
    if (g->shadowScale > 1e4f) g->shadowScale = 1e4f; /* 1 / 0: a shadow without blur */

    g->step = step * 1.05f > 1e-4f ? step * 1.05f : 1e-4f;
    float deep = -2.0f * g->step, far = 2.0f * g->step;
    const float none = -1e30f;
#define LEAST(X)                                                                                             \
    do {                                                                                                     \
        const float x_ = (X);                                                                                \
        if (!(x_ >= deep)) deep = rv_isfinite(x_) ? x_ : none;                                               \
    } while (0)
    if (r) {
        if (g->bend[0][0] != 0.0f) LEAST(g->bend[0][1] > 0.0f ? -1.0f / g->bend[0][1] : none);
        for (int k = 0; k < 3; ++k)
            if (g->blurPart[k + 1] != 0.0f)
                LEAST(g->blurAt[k] < g->blurAt[k + 1] ? g->blurAt[k] : g->blurAt[k + 1]);
        if (g->bendPart > 0.0f) LEAST(g->bendFrom < g->bendTo ? g->bendFrom : none);
    }
    float tone = 0.0f;
    if (g->tonePart > 0.0f) {
        LEAST(g->toneSlope < 0.0f ? g->toneAt + 1.0f / g->toneSlope : g->toneAt);
        tone = g->toneSlope < 0.0f ? 0.0f : g->tonePart;
    }
    if (g->ringPart > 0.0f) {
        const float move = __builtin_fabsf(g->ringMove[0]) + __builtin_fabsf(g->ringMove[1]);
        LEAST(-2.83f / g->ringScale - move - __builtin_fabsf(g->ringWidth));
        if (g->ringMask < 1.0f) far += 2.83f / g->ringScale + move + __builtin_fabsf(g->ringWidth);
    }
    if (g->lightDepth > 0.0f && !g->lightStroke) LEAST(-g->lightDepth - 2.0f * g->step - g->lightMove);
#undef LEAST
    if (g->lightMove < 0.0f) far -= g->lightMove;
    if (g->shadowPart > 0.0f && g->shadowScale > 0.0f) {
        const float reach =
            2.0f / g->shadowScale + __builtin_fabsf(g->shadowMove[0]) + __builtin_fabsf(g->shadowMove[1]);
        if (reach > far) far = reach;
    } else if (g->shadowPart > 0.0f) {
        far = 1e30f;
    }
    g->deep = deep;
    g->far = far;
    g->deepLod = rv_glass_blur(g, deep > none ? deep - 1.0f : deep);
    g->deepScale = vdupq_n_f32(1.0f + (g->white - 1.0f) * tone);
    return 1;
}

/* How much coordinates 0 or 1 change from one pixel to the next one to the right, at most, in any of the triangles */
static float rv_glass_step(const RvVert *v, const uint8_t *ok, size_t count, int strip, int second, float w,
                           float h) {
    float most = 0.0f;
    for (size_t k = 0; k + 2 < count; k += strip ? 1 : 3) {
        const RvVert *a = v + k, *b = a + 1, *c = a + 2;
        if (!ok[k] || !ok[k + 1] || !ok[k + 2]) continue;
        if (a->w != b->w || a->w != c->w) return 1e30f; /* in perspective it is not the same everywhere */
        const float area = (b->x - a->x) * (c->y - a->y) - (c->x - a->x) * (b->y - a->y);
        if (area == 0.0f) continue;
        const float bu = second ? b->u1 - a->u1 : b->u0 - a->u0, bv = second ? b->v1 - a->v1 : b->v0 - a->v0;
        const float cu = second ? c->u1 - a->u1 : c->u0 - a->u0, cv = second ? c->v1 - a->v1 : c->v0 - a->v0;
        const float du = (bu * (c->y - a->y) - cu * (b->y - a->y)) / area * w;
        const float dv = (bv * (c->y - a->y) - cv * (b->y - a->y)) / area * h;
        const float step = __builtin_sqrtf(du * du + dv * dv);
        if (step > most) most = step;
    }
    return most;
}
/* How much a field in a texture changes from texel to texel, at most: a look at every eighth place */
static float rv_glass_texel_step(const RvTex *t) {
    float most = 0.0f;
    if (t->pf != 115u || t->len < (size_t)t->h * t->pitch) return 1.0f;
    for (int y = 0; y + 1 < t->h; y += 8)
        for (int x = 0; x + 1 < t->w; x += 8) {
            const uint8_t *at = t->base + (size_t)y * t->pitch + (size_t)x * 8u;
            __fp16 here[8], below[4];
            memcpy(here, at, 16);
            memcpy(below, at + t->pitch, 8);
            if (here[3] != 1 || here[7] != 1 || below[3] != 1) continue;
            const float dx = (float)here[4] - (float)here[0], dy = (float)below[0] - (float)here[0];
            const float change = __builtin_sqrtf(dx * dx + dy * dy);
            if (change > most) most = change;
        }
    return most > 1.0f ? most : 1.0f;
}
