/* CPU rasteriser: one triangle.
 * Part of MalumV3DMetal.m, which is compiled as a whole. */
/* A sampler that enlarges with another filter than it shrinks with (Core Animation's for the magnificationFilter
 * "nearest"): the one for this many texels from pixel to pixel. */
static void rv_pick_filter(RvTex *t, float dux, float duy, float dvx, float dvy) {
    const float w = t->normalized ? (float)t->w : 1.0f, h = t->normalized ? (float)t->h : 1.0f;
    const float x = dux * dux * w * w + dvx * dvx * h * h, y = duy * duy * w * w + dvy * dvy * h * h;
    t->linear = ((x > y ? x : y) <= 1.0002f) != (t->nearest == 1);
}

/* The texels of a row that shows one for each pixel, from its first to its last; otherwise NULL */
static const uint8_t *rv_row_texels(const RvTex *T, float u, float v, float du, float dv, int n) {
    const float w = T->normalized ? (float)T->w : 1.0f, h = T->normalized ? (float)T->h : 1.0f;
    const float s = u * w, t = v * h, s1 = s + du * w * (float)(n - 1), t1 = t + dv * h * (float)(n - 1);
    const float sf = rv_floorf(s), tf = rv_floorf(t), at = T->linear ? 0.02f : 0.49f;
    const size_t bpp = T->pf == 115u ? 8u : 4u;
    if (__builtin_fabsf(s - sf - 0.5f) < at && __builtin_fabsf(t - tf - 0.5f) < at &&
        __builtin_fabsf(s1 - (sf + (float)n - 0.5f)) < at && __builtin_fabsf(t1 - t) < 0.02f && sf >= 0.0f &&
        tf >= 0.0f && sf + (float)n <= (float)T->w && tf < (float)T->h &&
        (size_t)tf * T->pitch + ((size_t)sf + (size_t)n) * bpp <= T->len)
        return T->base + (size_t)tf * T->pitch + (size_t)sf * bpp;
    return NULL;
}

static inline int rv_copies(const RvTex *t) {
    return !t->alpha && !t->around && (t->pf == 80u || t->pf == 81u || t->pf == 115u);
}
/* malum_byte_half for each byte. Threads that need it first at the same time all write the same. */
static const uint16_t *rv_halves(void) {
    static uint16_t table[256];
    static int there;
    if (!__atomic_load_n(&there, __ATOMIC_ACQUIRE)) {
        rv_half_table(table);
        __atomic_store_n(&there, 1, __ATOMIC_RELEASE);
    }
    return table;
}

/* A triangle of a layer that is tilted in perspective: not a value itself runs straight over the screen, but the value
 * divided by w. */
typedef struct {
    float at, dx, dy; /* value / w at the first vertex, and its change from pixel to pixel */
} RvPlane;
static RvPlane rv_plane(const RvVert *a, const RvVert *b, const RvVert *c, float inv, float va, float vb,
                        float vc) {
    const float e1 = vb - va, e2 = vc - va;
    return (RvPlane){va, (e1 * (c->y - a->y) - e2 * (b->y - a->y)) * inv,
                     (e2 * (b->x - a->x) - e1 * (c->x - a->x)) * inv};
}
/* The value at a point relative to the first vertex, and how it changes there */
static inline float rv_plane_value(const RvPlane *p, const RvPlane *q, float fx, float fy, float w, float *dx,
                                   float *dy) {
    const float v = (p->at + p->dx * fx + p->dy * fy) * w;
    *dx = (p->dx - v * q->dx) * w;
    *dy = (p->dy - v * q->dy) * w;
    return v;
}

/* For the edges that rv_qc_input draws. u, v: at the point x, y */
static inline void rv_set_slope(RvRaster *R, int stage, float dux, float duy, float dvx, float dvy, float u, float v,
                                float x, float y) {
    R->turned[stage] = (dux != 0.0f && duy != 0.0f) || (dvx != 0.0f && dvy != 0.0f);
    R->slope[stage][0] = dux;
    R->slope[stage][1] = duy;
    R->slope[stage][2] = dvx;
    R->slope[stage][3] = dvy;
    R->first[stage][0] = u + dux * (0.5f - x) + duy * (0.5f - y);
    R->first[stage][1] = v + dvx * (0.5f - x) + dvy * (0.5f - y);
}

/* The pixels of row yc whose centers are inside, by the top-left rule. 0: none */
static int rv_row(const RvRaster *R, const RvVert *const V[3], float yc, int *from, int *to) {
    int px0, px1;
    float xl = -1e30f, xr = 1e30f;
    int lInc = 1, rInc = 0, empty = 0;
    for (int k = 0; k < 3; ++k) {
        const RvVert *p = V[k], *q = V[(k + 1) % 3];
        float dx = q->x - p->x, dy = q->y - p->y;
        /* inside: E = dx*(yc - p.y) - dy*(x - p.x) >= 0 */
        float Ac = -dy, Cc = dx * (yc - p->y) + dy * p->x;
        int topLeft = (dy < 0.0f) || (dy == 0.0f && dx > 0.0f);
        if (Ac == 0.0f) {
            if (Cc < 0.0f || (Cc == 0.0f && !topLeft)) {
                empty = 1;
                break;
            }
        } else {
            float t = rv_edge_x(p->x, p->y, q->x, q->y, yc);
            if (Ac > 0.0f) {
                if (t > xl) {
                    xl = t;
                    lInc = topLeft;
                }
            } else {
                if (t < xr) {
                    xr = t;
                    rInc = topLeft;
                }
            }
        }
    }
    if (empty) return 0;
    if (xl < -1e29f)
        px0 = R->clipX0;
    else {
        float f = xl - 0.5f;
        px0 = lInc ? (int)rv_ceilf(f) : (int)rv_floorf(f) + 1;
    }
    if (xr > 1e29f)
        px1 = R->clipX1 - 1;
    else {
        float f = xr - 0.5f;
        px1 = rInc ? (int)rv_floorf(f) : (int)rv_ceilf(f) - 1;
    }
    if (px0 < R->clipX0) px0 = R->clipX0;
    if (px1 > R->clipX1 - 1) px1 = R->clipX1 - 1;
    *from = px0;
    *to = px1;
    return px0 <= px1;
}

/* Rasterise the rows [fromRow, toRow) of one triangle (window coordinates) into R->dst. Rows do not depend on each other.
 * tilted: the layer is in perspective. A constant for the compiler, which leaves that part out for the flat ones. */
static inline __attribute__((always_inline)) void rv_raster_any(RvRaster *R, const RvVert *a, const RvVert *b,
                                                                const RvVert *c, int fromRow, int toRow,
                                                                const int tilted) {
    float area = (b->x - a->x) * (c->y - a->y) - (c->x - a->x) * (b->y - a->y);
    if (!(area > 1e-6f || area < -1e-6f) || !rv_isfinite(area)) return;
    if (area < 0.0f) {
        const RvVert *t = b;
        b = c;
        c = t;
        area = -area;
    }
    /* Attribute gradients: A(x,y) = A_a + dAdx*(x - a.x) + dAdy*(y - a.y) */
    float e1x = b->x - a->x, e1y = b->y - a->y, e2x = c->x - a->x, e2y = c->y - a->y;
    float inv = 1.0f / area;
#define RV_GRAD(F, DX, DY)                                                                                   \
    float DX = ((b->F - a->F) * e2y - (c->F - a->F) * e1y) * inv;                                            \
    float DY = ((c->F - a->F) * e1x - (b->F - a->F) * e2x) * inv;
    RV_GRAD(u0, du0x, du0y)
    RV_GRAD(v0, dv0x, dv0y)
    RV_GRAD(u1, du1x, du1y)
    RV_GRAD(v1, dv1x, dv1y)
#undef RV_GRAD
    float pu0 = __builtin_sqrtf(du0x * du0x + du0y * du0y), pv0 = __builtin_sqrtf(dv0x * dv0x + dv0y * dv0y);
    float pu1 = __builtin_sqrtf(du1x * du1x + du1y * du1y), pv1 = __builtin_sqrtf(dv1x * dv1x + dv1y * dv1y);
    int constColor = (a->r == b->r && a->r == c->r && a->g == b->g && a->g == c->g && a->b == b->b &&
                      a->b == c->b && a->a == b->a && a->a == c->a);
    float drx = 0, dry = 0, dgx = 0, dgy = 0, dbx = 0, dby = 0, dax = 0, day = 0;
    if (!constColor) {
        drx = ((b->r - a->r) * e2y - (c->r - a->r) * e1y) * inv;
        dry = ((c->r - a->r) * e1x - (b->r - a->r) * e2x) * inv;
        dgx = ((b->g - a->g) * e2y - (c->g - a->g) * e1y) * inv;
        dgy = ((c->g - a->g) * e1x - (b->g - a->g) * e2x) * inv;
        dbx = ((b->b - a->b) * e2y - (c->b - a->b) * e1y) * inv;
        dby = ((c->b - a->b) * e1x - (b->b - a->b) * e2x) * inv;
        dax = ((b->a - a->a) * e2y - (c->a - a->a) * e1y) * inv;
        day = ((c->a - a->a) * e1x - (b->a - a->a) * e2x) * inv;
    }
    uint32_t cmr = rv_q256(a->r), cmg = rv_q256(a->g), cmb = rv_q256(a->b), cma = rv_q256(a->a);
    int whiteColor = constColor && cmr == 256u && cmg == 256u && cmb == 256u && cma == 256u;
    uint32_t solid = rv_color_bgra(a->r, a->g, a->b, a->a);

    float minY = a->y, maxY = a->y;
    if (b->y < minY) minY = b->y;
    if (b->y > maxY) maxY = b->y;
    if (c->y < minY) minY = c->y;
    if (c->y > maxY) maxY = c->y;
    int y0 = (int)rv_ceilf(minY - 0.5f), y1 = (int)rv_floorf(maxY - 0.5f);
    if (y0 < R->clipY0) y0 = R->clipY0;
    if (y1 > R->clipY1 - 1) y1 = R->clipY1 - 1;
    if (y0 < fromRow) y0 = fromRow;
    if (y1 > toRow - 1) y1 = toRow - 1;
    if (y0 > y1) return;

    const RvVert *V[3] = {a, b, c};
    /* Texture mapping that is exactly one texel per pixel, texel-aligned: sample without filtering. */
    int t0Fast = 0;
    if (R->hasT0 && (R->fs == RV_FS_TEX) && !R->t0.alphaOnly) {
        /* one texel per pixel along x and no shear: each span reads one texel row */
        float stepX = R->t0.normalized ? du0x * (float)R->t0.w : du0x;
        float shear = R->t0.normalized ? dv0x * (float)R->t0.h : dv0x;
        if (stepX > 0.999f && stepX < 1.001f && shear > -0.001f && shear < 0.001f) t0Fast = 1;
    }

    /* Nothing but the picture or the colour itself, and at most "over" as blending, into an RGBA16Float target. */
    const int plainHalf = R->dstPf == 115u && R->wmask == 15u && !R->plusD && !R->needDst && !R->blendFn &&
                          !R->dstAlpha && constColor && (!R->blendOn || rv_source_over(R));
    const int picture = plainHalf && whiteColor && R->hasT0 && !R->gradient &&
                        (R->t0.pf == 80u || R->t0.pf == 81u || R->t0.pf == 115u) && !R->t0.alphaOnly &&
                        !R->t0.alpha && !R->cprog[0];
    const int plainPicture =
        picture &&
        (R->fs == RV_FS_TEX || (R->fs == RV_FS_QC && R->qcOp == RV_OP_IMG && R->texFn == RV_TF_NONE &&
                                (R->qcIn0 == RV_IN_SRC || (R->qcIn0 == RV_IN_XRG && R->t0.pf != 115u))));
    /* The picture inside a shape with a soft edge: a window with round corners */
    const int cutPicture = picture && R->fs == RV_FS_QC && R->qcOp == RV_OP_MUA && R->texFn == RV_TF_NONE &&
                           !R->cprog[1] &&
                           (R->qcIn0 == RV_IN_SRC || (R->qcIn0 == RV_IN_XRG && R->t0.pf != 115u)) &&
                           (R->qcIn1 == RV_IN_CIR || R->qcIn1 == RV_IN_SQR || R->qcIn1 == RV_IN_SUP);
    /* The colour inside such a shape */
    const int plainShape = plainHalf && R->fs == RV_FS_QC && R->qcOp == RV_OP_IMG && R->texFn == RV_TF_NONE &&
                           !R->gradient && !R->cprog[0] &&
                           (R->qcIn0 == RV_IN_CIR || R->qcIn0 == RV_IN_SQR || R->qcIn0 == RV_IN_SUP);
    const uint32_t noAlpha = R->fs == RV_FS_QC && R->qcIn0 == RV_IN_XRG ? 0xff000000u : 0u;
    const uint16_t *const halves = rv_halves();
    /* Whole rows at once for what has no shorter way below */
    const int runs = !tilted && rv_run_can(R);

    RvPlane plane[9];
    if (tilted) {
        const float wa = 1.0f / a->w, wb = 1.0f / b->w, wc = 1.0f / c->w;
        const float values[9][3] = {{1, 1, 1},
                                    {a->u0, b->u0, c->u0},
                                    {a->v0, b->v0, c->v0},
                                    {a->u1, b->u1, c->u1},
                                    {a->v1, b->v1, c->v1},
                                    {a->r, b->r, c->r},
                                    {a->g, b->g, c->g},
                                    {a->b, b->b, c->b},
                                    {a->a, b->a, c->a}};
        for (int k = 0; k < 9; ++k)
            plane[k] = rv_plane(a, b, c, inv, values[k][0] * wa, values[k][1] * wb, values[k][2] * wc);
        t0Fast = 0;
    }
    const int linear0 = R->t0.linear, linear1 = R->t1.linear;
    if (R->hasT0 && R->t0.nearest) rv_pick_filter(&R->t0, du0x, du0y, dv0x, dv0y);
    if (R->hasT1 && R->t1.nearest) rv_pick_filter(&R->t1, du1x, du1y, dv1x, dv1y);
    rv_set_slope(R, 0, du0x, du0y, dv0x, dv0y, a->u0, a->v0, a->x, a->y);
    rv_set_slope(R, 1, du1x, du1y, dv1x, dv1y, a->u1, a->v1, a->x, a->y);

    /* A flat triangle goes row by row, a tilted one pixel by pixel. */
    for (int py = y0 - 1, px0 = 0, px1 = -1, last = -1;;) {
        if (px1 >= last) { /* the next row */
            if (++py > y1) break;
            if (!rv_row(R, V, (float)py + 0.5f, &px0, &last)) {
                px1 = last;
                continue;
            }
            px1 = tilted ? px0 : last;
        } else
            px0 = ++px1;
        const float yc = (float)py + 0.5f;
        size_t rowOff = (size_t)py * R->dstPitch;
        NSUInteger dbpp = malum_bpp(R->dstPf);
        if (rowOff + (size_t)(px1 + 1) * dbpp > R->dstLen) continue;
        uint8_t *row = R->dst + rowOff;
        int n = px1 - px0 + 1;
        R->pixels += (uint64_t)n;
        float fx = (float)px0 + 0.5f - a->x, fy = yc - a->y;
        float u0 = a->u0 + du0x * fx + du0y * fy, v0 = a->v0 + dv0x * fx + dv0y * fy;
        float u1 = a->u1 + du1x * fx + du1y * fy, v1 = a->v1 + dv1x * fx + dv1y * fy;
        float cr = a->r, cg = a->g, cb = a->b, ca = a->a;
        if (!constColor) {
            cr += drx * fx + dry * fy;
            cg += dgx * fx + dgy * fy;
            cb += dbx * fx + dby * fy;
            ca += dax * fx + day * fy;
        }
        if (tilted) {
            const float w = 1.0f / (plane[0].at + plane[0].dx * fx + plane[0].dy * fy);
            float *const to[8][3] = {{&u0, &du0x, &du0y}, {&v0, &dv0x, &dv0y}, {&u1, &du1x, &du1y},
                                     {&v1, &dv1x, &dv1y}, {&cr, &drx, &dry},   {&cg, &dgx, &dgy},
                                     {&cb, &dbx, &dby},   {&ca, &dax, &day}};
            for (int k = 0; k < (constColor ? 4 : 8); ++k)
                *to[k][0] = rv_plane_value(&plane[k + 1], &plane[0], fx, fy, w, to[k][1], to[k][2]);
            pu0 = __builtin_sqrtf(du0x * du0x + du0y * du0y);
            pv0 = __builtin_sqrtf(dv0x * dv0x + dv0y * dv0y);
            pu1 = __builtin_sqrtf(du1x * du1x + du1y * du1y);
            pv1 = __builtin_sqrtf(dv1x * dv1x + dv1y * dv1y);
            if (R->hasT0 && R->t0.nearest) rv_pick_filter(&R->t0, du0x, du0y, dv0x, dv0y);
            if (R->hasT1 && R->t1.nearest) rv_pick_filter(&R->t1, du1x, du1y, dv1x, dv1y);
            rv_set_slope(R, 0, du0x, du0y, dv0x, dv0y, u0, v0, (float)px0 + 0.5f, yc);
            rv_set_slope(R, 1, du1x, du1y, dv1x, dv1y, u1, v1, (float)px0 + 0.5f, yc);
        }
        int fastBgra = (R->dstPf == 80u || R->dstPf == 81u) && R->wmask == 15u && !R->plusD && !R->needDst &&
                       !R->blendFn;

        if (R->texFn == RV_TF_CM4 && R->unbounded && R->dstPf == 115u && !R->blendOn &&
            R->blendFn == RV_BF_NONE && !R->plusD) {
            for (int i = 0; i < n; ++i) {
                uint8_t *pixel = row + (size_t)(px0 + i) * 8;
                __fp16 d[4];
                float src[4], out[4];
                memcpy(d, pixel, sizeof(d));
                fragment_input(R, 0, u0 + i * du0x, v0 + i * dv0x, pu0, pv0, d, src);
                transform_rgba(R->hk, src, out);
                for (int c = 0; c < 4; ++c)
                    if (R->wmask & (8u >> c)) d[c] = out[c];
                memcpy(pixel, d, sizeof(d));
            }
            continue;
        }
        if ((R->blendFn == RV_BF_ADC || R->blendFn == RV_BF_LTN) && R->unbounded && R->dstPf == 115u && R->texFn == RV_TF_NONE &&
            (R->fs == RV_FS_COLOR ||
             (R->fs == RV_FS_QC && (R->qcOp == RV_OP_IMG || R->qcOp == RV_OP_MUA || R->qcOp == RV_OP_M1A)))) {
            for (int i = 0; i < n; ++i) {
                __fp16 d[4];
                uint8_t *pixel = row + (size_t)(px0 + i) * sizeof(d);
                memcpy(d, pixel, sizeof(d));
                float src[4] = {1, 1, 1, 1};
                float tint[] = {cr + i * drx, cg + i * dgx, cb + i * dbx, ca + i * dax};
                float weight = 1;
                if (R->fs == RV_FS_QC) {
                    fragment_input(R, 0, u0 + i * du0x, v0 + i * dv0x, pu0, pv0, d, src);
                    if (R->qcOp != RV_OP_IMG) {
                        float mask[4];
                        fragment_input(R, 1, u1 + i * du1x, v1 + i * dv1x, pu1, pv1, d, mask);
                        weight = R->qcOp == RV_OP_MUA ? mask[3] : 1 - mask[3];
                    }
                }
                for (int c = 0; c < 4; ++c)
                    src[c] = (__fp16)(src[c] * tint[c]) * weight;
                if (R->blendFn == RV_BF_LTN)
                    lighten_extended(d, src, R->wmask);
                else
                    add_extended(d, src, R->wmask);
                memcpy(pixel, d, sizeof(d));
            }
            continue;
        }
        if (R->fs == RV_FS_GLASS_WHOLE) {
            const float at[4] = {u0, v0, u1, v1}, right[4] = {du0x, dv0x, du1x, dv1x}, down[4] = {du0y, dv0y, du1y, dv1y};
            rv_glass_row(R, row, px0, n, py, at, right, down);
            continue;
        }
        if (R->sdfPath) {
            /* float SDF path (spec: rv_sdf_image, rv_sample_h4, rv_sdf_union, rv_dkf) */
            float sw = 1.0f, sh = 1.0f;
            if (R->qcIn0 == RV_IN_SRC && R->t0.normalized) {
                sw = (float)R->t0.w;
                sh = (float)R->t0.h;
            }
            /* fwidth of the distance (unit-gradient field): half the L1 texcoord step per pixel */
            float fwS = 0.5f * (__builtin_fabsf(du0x) * sw + __builtin_fabsf(dv0x) * sh +
                                __builtin_fabsf(du0y) * sw + __builtin_fabsf(dv0y) * sh);
            for (int i = 0; i < n; ++i, u0 += du0x, v0 += dv0x) {
                int px = px0 + i;
                float sd[4];
                if (R->texFn == RV_TF_RIM && (R->qcIn0 == RV_IN_REF || R->qcIn0 == RV_IN_SCF)) {
                    /* fwidth by forward differences along the pixel axes */
                    float d = rv_rim_field(R, u0, v0);
                    float dx = rv_rim_field(R, u0 + du0x, v0 + dv0x) - d;
                    float dy = rv_rim_field(R, u0 + du0y, v0 + dv0y) - d;
                    float cov =
                        rv_sdf_rim(d, __builtin_fabsf(dx) + __builtin_fabsf(dy), R->hk[0], R->hk[1] != 0.0f);
                    if (cov <= 0.0f) continue;
                    float fi = (float)i;
                    uint32_t col = constColor ? solid
                                              : rv_color_bgra(cr + drx * fi, cg + dgx * fi, cb + dbx * fi,
                                                              ca + dax * fi);
                    uint32_t k = (uint32_t)(cov * 256.0f + 0.5f);
                    uint32_t src = rv_mod_color(col, k, k, k, k);
                    uint32_t dpx = rv_dst_read(R, row, px, py);
                    uint32_t out = rv_blend(R, src, dpx);
                    if (R->wmask != 15u) out = rv_apply_wmask(R->wmask, out, dpx);
                    rv_dst_write(R, row, px, py, out);
                    continue;
                }
                float c4[4];
                if (R->texFn == RV_TF_KFH) {
                    const float right[2] = {du0x, dv0x}, down[2] = {du0y, dv0y};
                    if (!rv_kfh(R, px, py, u0, v0, right, down, c4)) continue;
                    uint32_t dpx = rv_dst_read(R, row, px, py);
                    uint32_t out = rv_blend(R, rv_pack_premul(c4), dpx);
                    if (R->wmask != 15u) out = rv_apply_wmask(R->wmask, out, dpx);
                    rv_dst_write(R, row, px, py, out);
                    continue;
                }
                rv_sdf_sample(R, u0, v0, sd);
                if (R->texFn == RV_TF_RIM) {
                    float fw = fwS; /* distance in texcoord units: unit gradient */
                    float cov = rv_sdf_rim(sd[0], fw, R->hk[0], R->hk[1] != 0.0f);
                    if (cov <= 0.0f) continue;
                    float fi = (float)i;
                    uint32_t col = constColor ? solid
                                              : rv_color_bgra(cr + drx * fi, cg + dgx * fi, cb + dbx * fi,
                                                              ca + dax * fi);
                    uint32_t k = (uint32_t)(cov * 256.0f + 0.5f);
                    uint32_t src = rv_mod_color(col, k, k, k, k);
                    uint32_t dpx = rv_dst_read(R, row, px, py);
                    uint32_t out = rv_blend(R, src, dpx);
                    if (R->wmask != 15u) out = rv_apply_wmask(R->wmask, out, dpx);
                    rv_dst_write(R, row, px, py, out);
                    continue;
                }
                if (R->texFn == RV_TF_DFF) {
                    /* ShaderUtils::sdf_fill (generic 60, "Tdff"): u0 = hk[0..3], u1 (fill RGBA) = hk[4..7] */
                    float d = sd[0] + R->hk[0];
                    if (d > 1.0f) continue;
                    float fw = fwS < 1e-4f ? 1e-4f : (fwS > 1.0f ? 1.0f : fwS);
                    float cov = rv_satf(sd[3]) * rv_satf(-d / fw + 0.5f);
                    if (cov <= 0.0f) continue;
                    float c4[4] = {R->hk[4] * cov, R->hk[5] * cov, R->hk[6] * cov, R->hk[7] * cov};
                    uint32_t src = rv_pack_premul(c4);
                    uint32_t dpx = rv_dst_read(R, row, px, py);
                    uint32_t out = R->blendFn == RV_BF_VCM   ? rv_vcm_sover(R, src, dpx)
                                   : R->blendFn == RV_BF_ADC ? add_channels(src, dpx)
                                   : R->blendFn == RV_BF_DRK ? rv_blend_drk(src, dpx)
                                   : R->blendFn == RV_BF_LTN ? rv_blend_ltn(src, dpx)
                                                             : rv_blend(R, src, dpx);
                    if (R->wmask != 15u) out = rv_apply_wmask(R->wmask, out, dpx);
                    rv_dst_write(R, row, px, py, out);
                    continue;
                }
                if (R->floatOut) {
                    uint16_t *hp = (uint16_t *)(row + (size_t)px * 8u);
                    float o[4] = {sd[0], sd[1], sd[2], sd[3]};
                    if (R->blendFn == RV_BF_SDFU) {
                        float d[4];
                        for (int c = 0; c < 4; ++c)
                            d[c] = rv_half_to_float(hp[c]);
                        rv_sdf_union(sd, d, R->sdfK, o);
                    }
                    for (int c = 0; c < 4; ++c)
                        if (R->wmask & (8u >> c)) hp[c] = rv_float_to_half(o[c]);
                    continue;
                }
                if (!rv_dkf(R->hk, sd, fwS, c4)) continue; /* discard_fragment */
                uint32_t src = rv_pack_premul(c4);
                uint32_t dpx = rv_dst_read(R, row, px, py);
                uint32_t out = R->blendFn == RV_BF_VCM ? rv_vcm_sover(R, src, dpx) : rv_blend(R, src, dpx);
                if (R->wmask != 15u) out = rv_apply_wmask(R->wmask, out, dpx);
                rv_dst_write(R, row, px, py, out);
            }
            continue;
        }

        if (plainHalf && R->fs == RV_FS_COLOR) {
            uint8_t *d = row + (size_t)px0 * 8u;
            const rv_half4 colour = {(__fp16)rv_satf(a->r), (__fp16)rv_satf(a->g), (__fp16)rv_satf(a->b),
                                     (__fp16)rv_satf(a->a)};
            if (R->blendOn && colour.w < 1)
                rv_span_solid_over_half(d, colour, n);
            else
                for (int i = 0; i < n; ++i)
                    memcpy(d + (size_t)i * 8u, &colour, 8);
            continue;
        }
        if (plainShape) {
            const rv_half4 colour = {(__fp16)rv_satf(a->r), (__fp16)rv_satf(a->g), (__fp16)rv_satf(a->b),
                                     (__fp16)rv_satf(a->a)};
            uint8_t *d = row + (size_t)px0 * 8u;
#define RV_COVER(I)                                                                                          \
    (rv_qc_input(R, R->qcIn0, &R->t0, R->hasT0, u0 + (float)(I) * du0x, v0 + (float)(I) * dv0x, pu0, pv0, 0, \
                 0u) >>                                                                                      \
     24)
            for (int i = 0, m; i < n; i += m) {
                m = n - i < 16 ? n - i : 16;
                /* all of a line is inside if both of its ends are: these shapes have no dents */
                if (RV_COVER(i) == 255u && RV_COVER(i + m - 1) == 255u) {
                    if (R->blendOn && colour.w < 1)
                        rv_span_solid_over_half(d + (size_t)i * 8u, colour, m);
                    else
                        for (int k = i; k < i + m; ++k)
                            memcpy(d + (size_t)k * 8u, &colour, 8);
                } else {
                    for (int k = i; k < i + m; ++k)
                        rv_cover_half(d + (size_t)k * 8u, colour, RV_COVER(k), R->blendOn);
                }
            }
#undef RV_COVER
            continue;
        }
        const uint8_t *from =
            plainPicture || cutPicture ? rv_row_texels(&R->t0, u0, v0, du0x, dv0x, n) : NULL;
        if (from && plainPicture) {
            uint8_t *to = row + (size_t)px0 * 8u;
            if (R->t0.pf == 115u)
                rv_span_half_to_half(to, from, n, R->blendOn);
            else
                rv_span_bgra_to_half(to, from, n, R->blendOn, noAlpha, halves);
            continue;
        }
        if (from) { /* cutPicture */
            const size_t bpp = R->t0.pf == 115u ? 8u : 4u;
            uint8_t *to = row + (size_t)px0 * 8u;
#define RV_COVER(I)                                                                                          \
    (rv_qc_input(R, R->qcIn1, &R->t1, R->hasT1, u1 + (float)(I) * du1x, v1 + (float)(I) * dv1x, pu1, pv1, 1, \
                 0u) >>                                                                                      \
     24)
            for (int i = 0, m; i < n; i += m) {
                m = n - i < 16 ? n - i : 16;
                if (RV_COVER(i) == 255u && RV_COVER(i + m - 1) == 255u) {
                    if (bpp == 8u)
                        rv_span_half_to_half(to + (size_t)i * 8u, from + (size_t)i * 8u, m, R->blendOn);
                    else
                        rv_span_bgra_to_half(to + (size_t)i * 8u, from + (size_t)i * 4u, m, R->blendOn,
                                             noAlpha, halves);
                    continue;
                }
                for (int k = i; k < i + m; ++k) {
                    rv_half4 texel;
                    if (bpp == 8u)
                        memcpy(&texel, from + (size_t)k * 8u, 8);
                    else {
                        uint32_t c;
                        memcpy(&c, from + (size_t)k * 4u, 4);
                        texel = rv_half4_of_bgra(c | noAlpha, halves);
                    }
                    rv_cover_half(to + (size_t)k * 8u, texel, RV_COVER(k), R->blendOn);
                }
            }
            continue;
#undef RV_COVER
        }
        if (R->fs == RV_FS_COLOR && constColor && fastBgra) {
            uint32_t *d = (uint32_t *)row + px0;
            if (!R->blendOn || (solid >> 24) == 255u) {
                for (int i = 0; i < n; ++i)
                    d[i] = solid;
            } else {
                for (int i = rv_source_over(R) ? rv_span_solid_over_bgra(d, solid, n) : 0; i < n; ++i)
                    d[i] = rv_blend(R, solid, d[i]);
            }
            continue;
        }
        if (t0Fast && whiteColor && fastBgra && (R->t0.pf == 80u || R->t0.pf == 81u)) {
            float s = R->t0.normalized ? u0 * (float)R->t0.w : u0;
            float t = R->t0.normalized ? v0 * (float)R->t0.h : v0;
            float fs = s - rv_floorf(s), ft = t - rv_floorf(t);
            int aligned = !R->t0.linear || (fs > 0.49f && fs < 0.51f && ft > 0.49f && ft < 0.51f);
            int tsx = (int)rv_floorf(s), tsy = (int)rv_floorf(t);
            if (aligned && tsy >= 0 && tsy < R->t0.h && tsx >= 0 && tsx + n <= R->t0.w &&
                (size_t)tsy * R->t0.pitch + (size_t)(tsx + n) * 4u <= R->t0.len) {
                const uint32_t *srow = (const uint32_t *)(R->t0.base + (size_t)tsy * R->t0.pitch) + tsx;
                uint32_t *d = (uint32_t *)row + px0;
                if (!R->blendOn) {
                    memcpy(d, srow, (size_t)n * 4u);
                } else if (rv_source_over(R)) {
                    for (int i = rv_span_bgra_over_bgra(d, srow, n); i < n; ++i) {
                        uint32_t sp = srow[i];
                        if ((sp >> 24) == 255u)
                            d[i] = sp;
                        else if (sp != 0u)
                            d[i] = rv_blend(R, sp, d[i]);
                    }
                } else {
                    for (int i = 0; i < n; ++i)
                        d[i] = rv_blend(R, srow[i], d[i]);
                }
                continue;
            }
        }
        if (runs) {
            RvRunRow w = {{{u0, v0, du0x, dv0x, pu0, pv0, NULL}, {u1, v1, du1x, dv1x, pu1, pv1, NULL}},
                          {cr, cg, cb, ca},
                          {drx, dgx, dbx, dax},
                          constColor};
            if (R->hasT0 && !R->gradient && rv_copies(&R->t0)) w.at[0].from = rv_row_texels(&R->t0, u0, v0, du0x, dv0x, n);
            if (R->hasT1 && rv_copies(&R->t1)) w.at[1].from = rv_row_texels(&R->t1, u1, v1, du1x, dv1x, n);
            rv_run_row(R, row + (size_t)px0 * dbpp, n, &w);
            continue;
        }
        for (int i = 0; i < n; ++i) {
            int px = px0 + i;
            uint32_t mr, mg, mb, ma;
            if (constColor) {
                mr = cmr;
                mg = cmg;
                mb = cmb;
                ma = cma;
            } else {
                mr = rv_q256(cr);
                mg = rv_q256(cg);
                mb = rv_q256(cb);
                ma = rv_q256(ca);
            }
            uint32_t src;
            uint32_t dpx =
                (R->blendOn || R->wmask != 15u || R->plusD || R->needDst) ? rv_dst_read(R, row, px, py) : 0u;
            switch (R->fs) {
            case RV_FS_COLOR:
                src = constColor ? solid : rv_color_bgra(cr, cg, cb, ca);
                break;
            case RV_FS_TEX:
            case RV_FS_TEX_ALPHA:
                src = R->hasT0 ? rv_sample(&R->t0, u0, v0) : 0xffffffffu;
                if (!(mr == 256u && mg == 256u && mb == 256u && ma == 256u))
                    src = rv_mod_color(src, mr, mg, mb, ma);
                break;
            case RV_FS_TEX_MASK: {
                src = R->hasT0 ? rv_sample(&R->t0, u0, v0) : 0xffffffffu;
                uint32_t m = R->hasT1 ? (rv_sample(&R->t1, u1, v1) >> 24) : 255u;
                uint32_t mm = m + (m >> 7); /* 0..256 */
                src = rv_mod_color(src, (mr * mm) >> 8, (mg * mm) >> 8, (mb * mm) >> 8, (ma * mm) >> 8);
                break;
            }
            case RV_FS_QC: {
                if (R->texFn == RV_TF_CMA) {
                    /* UberShader "cma": (rgb * a, a) of the vertex colour */
                    src = rv_mod_color(0xffffffffu, (mr * ma) >> 8, (mg * ma) >> 8, (mb * ma) >> 8, ma);
                    break;
                }
                src = rv_qc_input(R, R->qcIn0, &R->t0, R->hasT0, u0, v0, pu0, pv0, 0, dpx);
                if (R->texFn == RV_TF_SPL || R->texFn == RV_TF_S1A) {
                    /* UberShader tfn=11 ("spl") / 12: vertex colour * in0.a (or 1 - in0.a) */
                    uint32_t a0 = src >> 24;
                    if (R->texFn == RV_TF_S1A) a0 = 255u - a0;
                    uint32_t k = a0 + (a0 >> 7);
                    src =
                        rv_mod_color(0xffffffffu, (mr * k) >> 8, (mg * k) >> 8, (mb * k) >> 8, (ma * k) >> 8);
                    break;
                }
                if (R->qcOp == RV_OP_LRP || R->qcOp == RV_OP_ADD) {
                    uint32_t s1 = rv_qc_input(R, R->qcIn1, &R->t1, R->hasT1, u1, v1, pu1, pv1, 1, dpx);
                    uint32_t o = 0u;
                    if (R->qcOp == RV_OP_LRP) {
                        /* UberShader tfn=7 ("lrp"): mix(in1, in0, colour.a) */
                        uint32_t w = ma > 256u ? 256u : ma, iw = 256u - w;
                        for (int sh = 0; sh < 32; sh += 8) {
                            uint32_t x = ((((s1 >> sh) & 255u) * iw + ((src >> sh) & 255u) * w + 128u) >> 8);
                            o |= (x > 255u ? 255u : x) << sh;
                        }
                    } else {
                        for (int sh = 0; sh < 32; sh += 8) {
                            uint32_t x = ((s1 >> sh) & 255u) + ((src >> sh) & 255u);
                            o |= (x > 255u ? 255u : x) << sh;
                        }
                    }
                    src = o;
                } else if (R->qcOp == RV_OP_PNC || R->qcOp == RV_OP_BDS || R->qcOp == RV_OP_BVC) {
                    uint32_t s1 = rv_qc_input(R, R->qcIn1, &R->t1, R->hasT1, u1, v1, pu1, pv1, 1, dpx);
                    uint32_t a0 = src >> 24;
                    if (R->qcOp == RV_OP_PNC) {
                        /* colour * in0.a * (1 - in1.a) */
                        uint32_t k = (a0 * (255u - (s1 >> 24)) + 127u) / 255u, kk = k + (k >> 7);
                        src = rv_mod_color(0xffffffffu, (mr * kk) >> 8, (mg * kk) >> 8, (mb * kk) >> 8,
                                           (ma * kk) >> 8);
                    } else if (R->qcOp == RV_OP_BDS) {
                        /* mix(in1, dest, in0.a) */
                        uint32_t o = 0u;
                        for (int sh = 0; sh < 32; sh += 8) {
                            uint32_t x =
                                (((s1 >> sh) & 255u) * (255u - a0) + ((dpx >> sh) & 255u) * a0 + 127u) / 255u;
                            o |= x << sh;
                        }
                        src = o;
                    } else {
                        /* vibrant_color_matrix(in0, in1): recolour in1, weighted by in0.a * colour.a */
                        uint32_t w = (a0 * (ma > 256u ? 256u : ma)) >> 8;
                        src =
                            R->vcmValid ? rv_vcm(R, s1, w + (w >> 7)) : rv_mod_color(s1, 51u, 51u, 51u, 51u);
                    }
                } else if (R->qcOp == RV_OP_MUA || R->qcOp == RV_OP_M1A) {
                    uint32_t m = rv_qc_input(R, R->qcIn1, &R->t1, R->hasT1, u1, v1, pu1, pv1, 1, dpx) >> 24;
                    if (R->qcOp == RV_OP_M1A) m = 255u - m;
                    uint32_t mm = m + (m >> 7);
                    src = rv_mod_color(src, (mr * mm) >> 8, (mg * mm) >> 8, (mb * mm) >> 8, (ma * mm) >> 8);
                } else if (R->qcOp == RV_OP_VCM) {
                    /* UberShader vibrant_color_matrix(image, dest): the matrix recolours the destination
                         * (backdrop), weighted by the stage alpha; no usable matrix: faint source instead */
                    if (R->vcmValid) {
                        uint32_t sa = ((src >> 24) * (ma > 256u ? 256u : ma)) >> 8;
                        src = rv_vcm(R, dpx, sa + (sa >> 7));
                    } else
                        src = rv_mod_color(src, 51u, 51u, 51u, 51u);
                } else if (R->texFn) {
                    /* second operand of mpc: the stage-1 image; with a single image the IR
                         * passes the (absent) stage-1 result, i.e. 0 - so mpc fades in0 per component */
                    uint32_t other =
                        (R->texFn == RV_TF_MIX && R->qcIn1 != RV_IN_NONE)
                            ? rv_qc_input(R, R->qcIn1, &R->t1, R->hasT1, u1, v1, pu1, pv1, 1, dpx)
                            : 0u;
                    src = rv_texfn(R, src, ma, other);
                } else if (!(mr == 256u && mg == 256u && mb == 256u && ma == 256u)) {
                    src = rv_mod_color(src, mr, mg, mb, ma);
                }
                break;
            }
            case RV_FS_SHADOW_ALPHA:
                src = R->hasT0 ? (rv_sample(&R->t0, u0, v0) & 0xff000000u) : 0xff000000u;
                break;
            case RV_FS_VBLUR:
                src = rv_vblur_pixel(R, u0, v0, u1, v1);
                break;
            case RV_FS_BLUR:
                src = rv_blur_pixel(R, u0, v0);
                break;
            case RV_FS_GLASS: {
                /* frosted platter: light tint inside the rounded rect, brighter 1px rim */
                float cov = 1.0f, rim = 0.0f;
                if (R->glassOk) {
                    float ax = u0 < 0 ? -u0 : u0, ay = v0 < 0 ? -v0 : v0;
                    float qx = ax - (R->glassHx - R->glassR), qy = ay - (R->glassHy - R->glassR);
                    float ox = qx > 0 ? qx : 0, oy = qy > 0 ? qy : 0;
                    float in = qx > qy ? qx : qy;
                    if (in > 0) in = 0;
                    float d = __builtin_sqrtf(ox * ox + oy * oy) + in - R->glassR;
                    float aa = pu0 > pv0 ? pu0 : pv0;
                    if (aa < 1e-3f) aa = 1e-3f;
                    cov = 0.5f - d / aa;
                    cov = cov < 0 ? 0 : (cov > 1 ? 1 : cov);
                    float e = (d / aa + 1.0f);
                    e = e < 0 ? -e : e;
                    rim = 1.0f - e;
                    rim = rim < 0 ? 0 : rim;
                }
                float a = (0.16f + 0.30f * rim) * cov;
                uint32_t q = (uint32_t)(a * 255.0f + 0.5f);
                src = q | (q << 8) | (q << 16) | (q << 24);
                break;
            }
            case RV_FS_GLASS_TEX: {
                /* Texture-backed Liquid Glass (glass_background_* with variable_blur_vert_lph):
                     * t1 = RGBA16F SDF texture (.r = signed distance, .a = mask), t0 = blurred backdrop.
                     * Applies GlassBackgroundUniforms face_cm0..2 (@80..103), face_opacity (@182), and
                     * optional GlassBackgroundUniformsExt max_luma_complement (@16) per AIR IR. */
                float sd[4] = {100.0f, 0.0f, 0.0f, 0.0f};
                if (R->hasT1) {
                    if (R->t1.pf == 115u || R->t1.pf == 113u || R->t1.pf == 114u)
                        rv_sample_h4(&R->t1, u1, v1, sd);
                    else {
                        uint32_t p = rv_sample(&R->t1, u1, v1);
                        sd[0] = (float)((p >> 16) & 255u) * (1.0f / 255.0f);
                        sd[3] = (float)(p >> 24) * (1.0f / 255.0f);
                    }
                }
                float sx = pu1 * (float)R->t1.w, sy = pv1 * (float)R->t1.h;
                float aa = sx > sy ? sx : sy;
                if (aa < 0.5f) aa = 0.5f;
                float cov = rv_satf(0.5f - sd[0] / aa) * rv_satf(sd[3]);
                if (cov <= 0.0f) {
                    src = 0u;
                    break;
                }
                float e = sd[0] / aa + 1.0f;
                if (e < 0.0f) e = -e;
                float rim = rv_satf(1.0f - e);
                if (R->hasT0 && R->t0.w > 0 && R->t0.h > 0) {
                    float du = 1.5f / (float)R->t0.w, dv = 1.5f / (float)R->t0.h;
                    uint32_t c0 = rv_sample(&R->t0, u0, v0);
                    uint32_t c1 = rv_sample(&R->t0, u0 - du, v0 - dv);
                    uint32_t c2 = rv_sample(&R->t0, u0 + du, v0 - dv);
                    uint32_t c3 = rv_sample(&R->t0, u0 - du, v0 + dv);
                    uint32_t c4 = rv_sample(&R->t0, u0 + du, v0 + dv);
                    float r =
                        (0.4f * ((c0 >> 16) & 255u) + 0.15f * (((c1 >> 16) & 255u) + ((c2 >> 16) & 255u) +
                                                               ((c3 >> 16) & 255u) + ((c4 >> 16) & 255u))) *
                        (1.0f / 255.0f);
                    float g =
                        (0.4f * ((c0 >> 8) & 255u) + 0.15f * (((c1 >> 8) & 255u) + ((c2 >> 8) & 255u) +
                                                              ((c3 >> 8) & 255u) + ((c4 >> 8) & 255u))) *
                        (1.0f / 255.0f);
                    float b = (0.4f * (c0 & 255u) +
                               0.15f * ((c1 & 255u) + (c2 & 255u) + (c3 & 255u) + (c4 & 255u))) *
                              (1.0f / 255.0f);
                    float a0 =
                        (0.4f * (c0 >> 24) + 0.15f * ((c1 >> 24) + (c2 >> 24) + (c3 >> 24) + (c4 >> 24))) *
                        (1.0f / 255.0f);
                    if (a0 > 1e-4f && a0 < 0.999f) {
                        float inv = 1.0f / a0;
                        r *= inv;
                        g *= inv;
                        b *= inv;
                    }
                    if (R->glassCmOk) {
                        float cr = r, cg = g, cb = b;
                        if (R->glassMlc > 0.0f) {
                            float luma = 0.212646f * r + 0.715332f * g + 0.0722046f * b;
                            float s = rv_satf(1.0f - luma * R->glassMlc);
                            float k = 1.0f + 0.300049f * (1.0f - s);
                            float sl = s * luma;
                            cr = sl + (s * r - sl) * k;
                            cg = sl + (s * g - sl) * k;
                            cb = sl + (s * b - sl) * k;
                        }
                        if (R->glassOp > 0.0f) {
                            const float *cm = R->glassCm;
                            float mr = cm[0] * cr + cm[1] * cg + cm[2] * cb + cm[3];
                            float mg = cm[4] * cr + cm[5] * cg + cm[6] * cb + cm[7];
                            float mb = cm[8] * cr + cm[9] * cg + cm[10] * cb + cm[11];
                            r += (mr - r) * R->glassOp;
                            g += (mg - g) * R->glassOp;
                            b += (mb - b) * R->glassOp;
                        }
                        float rimLift = 0.22f * rim;
                        float out[4] = {rv_satf(r + (1.0f - r) * rimLift) * cov,
                                        rv_satf(g + (1.0f - g) * rimLift) * cov,
                                        rv_satf(b + (1.0f - b) * rimLift) * cov, cov};
                        src = rv_pack_premul(out);
                    } else {
                        float frost = 0.12f + 0.25f * rim;
                        float out[4] = {(r + (1.0f - r) * frost) * cov, (g + (1.0f - g) * frost) * cov,
                                        (b + (1.0f - b) * frost) * cov, cov};
                        src = rv_pack_premul(out);
                    }
                } else if (R->glassCmOk && R->glassOp > 0.0f) {
                    float r = rv_satf(R->glassCm[3]), g = rv_satf(R->glassCm[7]), b = rv_satf(R->glassCm[11]);
                    float rimLift = 0.25f * rim;
                    float a = cov * (R->glassOp > 0.35f ? R->glassOp : 0.35f);
                    float out[4] = {rv_satf(r + (1.0f - r) * rimLift) * a,
                                    rv_satf(g + (1.0f - g) * rimLift) * a,
                                    rv_satf(b + (1.0f - b) * rimLift) * a, a};
                    src = rv_pack_premul(out);
                } else {
                    float a = (0.16f + 0.30f * rim) * cov;
                    uint32_t q = (uint32_t)(a * 255.0f + 0.5f);
                    src = q | (q << 8) | (q << 16) | (q << 24);
                }
                break;
            }
            default:
                src = 0u;
                break;
            }
            uint32_t out = R->blendFn == RV_BF_VCM   ? rv_vcm_sover(R, src, dpx)
                           : R->blendFn == RV_BF_CDG ? rv_blend_cdg(src, dpx)
                           : R->blendFn == RV_BF_DRK ? rv_blend_drk(src, dpx)
                           : R->blendFn == RV_BF_LTN ? rv_blend_ltn(src, dpx)
                           : R->blendFn == RV_BF_ADC ? add_channels(src, dpx)
                           : R->plusD                ? rv_blend_plusd(src, dpx)
                                                     : rv_blend(R, src, dpx);
            if (R->wmask != 15u) out = rv_apply_wmask(R->wmask, out, dpx);
            rv_dst_write(R, row, px, py, out);
            u0 += du0x;
            v0 += dv0x;
            u1 += du1x;
            v1 += dv1x;
            if (!constColor) {
                cr += drx;
                cg += dgx;
                cb += dbx;
                ca += dax;
            }
        }
    }
    R->t0.linear = linear0;
    R->t1.linear = linear1;
}

static __attribute__((noinline)) void rv_raster_tilted(RvRaster *R, const RvVert *a, const RvVert *b,
                                                       const RvVert *c, int fromRow, int toRow) {
    rv_raster_any(R, a, b, c, fromRow, toRow, 1);
}
static void rv_raster_rows(RvRaster *R, const RvVert *a, const RvVert *b, const RvVert *c, int fromRow,
                           int toRow) {
    if (a->w == b->w && a->w == c->w)
        rv_raster_any(R, a, b, c, fromRow, toRow, 0);
    else
        rv_raster_tilted(R, a, b, c, fromRow, toRow);
}

/* A large draw is done by all cores, in bands of rows: on the MT6893 one A55 took 140 ms for a picture. All of a draw's
 * triangles at once, as the two of a rectangle share their rows, and each time the cores have to be called costs time. */
enum { RV_BAND_ROWS = 16, RV_BANDS_FROM_PIXELS = 8192 };
#ifndef __DISPATCH_QUEUE__ /* a test has the SDK's */
extern void dispatch_apply_f(size_t n, void *queue, void *context, void (*work)(void *, size_t));
#endif

struct rv_bands {
    const RvRaster *R;
    const RvVert *v;
    const uint8_t *ok; /* which vertices are there; NULL: all */
    size_t count;
    int strip, row, rows;
    uint64_t pixels;
};
static inline int rv_there(const struct rv_bands *s, size_t k) {
    return !s->ok || (s->ok[k] && s->ok[k + 1] && s->ok[k + 2]);
}

static void rv_raster_band(void *context, size_t i) {
    struct rv_bands *s = (struct rv_bands *)context;
    RvRaster R = *s->R; /* only `pixels` changes while it draws */
    R.pixels = 0;
    const int row = s->row + (int)i * s->rows;
    for (size_t k = 0; k + 2 < s->count; k += s->strip ? 1 : 3)
        if (rv_there(s, k)) rv_raster_rows(&R, &s->v[k], &s->v[k + 1], &s->v[k + 2], row, row + s->rows);
    __atomic_fetch_add(&s->pixels, R.pixels, __ATOMIC_RELAXED);
}

/* A picture that is drawn into while it is read: the order of the rows then matters. */
static int rv_reads_target(const RvRaster *R, const RvTex *t, int has) {
    return has && t->base < R->dst + R->dstLen && R->dst < t->base + t->len;
}

/* What a pixel costs, about, a plain one being 1 */
static int rv_pixel_cost(const RvRaster *R) {
    switch (R->fs) {
    case RV_FS_COLOR:
    case RV_FS_TEX:
        return 1;
    case RV_FS_QC:
        return R->sdfPath ? 4 : R->qcOp == RV_OP_IMG && R->texFn == RV_TF_NONE ? 1 : 2;
    default:
        return 8; /* blurs and glass */
    }
}

/* Triangles one after the other, or a strip. Returns how many there are. */
static uint32_t rv_raster_draw(RvRaster *R, const RvVert *v, const uint8_t *ok, size_t count, int strip) {
    struct rv_bands s = {R, v, ok, count, strip, 0, 0, 0};
    float cost = 0.0f, top = 1e30f, bottom = -1e30f;
    uint32_t triangles = 0;
    for (size_t k = 0; k + 2 < count; k += strip ? 1 : 3) {
        if (!rv_there(&s, k)) continue;
        float x0 = 1e30f, x1 = -1e30f, y0 = 1e30f, y1 = -1e30f;
        for (int i = 0; i < 3; ++i) {
            const float x = rv_clampf(v[k + i].x, R->clipX0, R->clipX1), y = rv_clampf(v[k + i].y, R->clipY0, R->clipY1);
            x0 = __builtin_fminf(x0, x), x1 = __builtin_fmaxf(x1, x);
            y0 = __builtin_fminf(y0, y), y1 = __builtin_fmaxf(y1, y);
        }
        ++triangles;
        cost += 0.5f * (x1 - x0) * (y1 - y0) * (float)rv_pixel_cost(R);
        top = __builtin_fminf(top, y0), bottom = __builtin_fmaxf(bottom, y1);
    }
    if (!triangles) return 0;
    s.row = (int)rv_floorf(top);
    const int rows = (int)rv_ceilf(bottom) + 1 - s.row;
    /* A draw that costs much for its size gets lower bands, so that no core waits long for the last one. */
    s.rows = rows / 24 < 4 ? 4 : rows / 24 > RV_BAND_ROWS ? RV_BAND_ROWS : rows / 24;
    if (!(cost >= (float)RV_BANDS_FROM_PIXELS) || rows < 2 * s.rows || rv_reads_target(R, &R->t0, R->hasT0) ||
        rv_reads_target(R, &R->t1, R->hasT1)) {
        for (size_t k = 0; k + 2 < count; k += strip ? 1 : 3)
            if (rv_there(&s, k)) rv_raster_rows(R, &v[k], &v[k + 1], &v[k + 2], R->clipY0, R->clipY1);
        return triangles;
    }
    dispatch_apply_f((size_t)((rows + s.rows - 1) / s.rows), NULL, &s, rv_raster_band);
    R->pixels += s.pixels;
    return triangles;
}
