/* CPU rasteriser: rows of pixels, up to 64 at a time, with half floats in vectors of eight.
 * Part of MalumV3DMetal.m, which is compiled as a whole. */
/* The general loop of rv_raster_any takes each pixel through all steps (read the picture, the mask, the function, blend, write)
 * with 8 bits per channel. Most of a desktop's draws go the same way for a whole row, so here each step is done for a run of
 * pixels before the next one. rv_run_can says which draws; the general loop does the others, and is what this one is tested
 * against. */

enum { RV_RUN = 64, RV_RUN_LINE = 640 };
typedef struct {
    float16x8_t c[4]; /* red, green, blue, alpha of eight pixels */
} rv_px;
typedef struct {
    rv_px p[RV_RUN / 8];
} RvRun;
typedef __fp16 rv_texels[RV_RUN][4] __attribute__((aligned(16)));

static inline float16x8_t rv_sat8(float16x8_t x) {
    return vminnmq_f16(vmaxnmq_f16(x, vdupq_n_f16(0)), vdupq_n_f16(1));
}
static inline float32x4_t rv_sat4(float32x4_t x) {
    return vminnmq_f32(vmaxnmq_f32(x, vdupq_n_f32(0)), vdupq_n_f32(1));
}
static inline float16x8_t rv_of_bytes(uint8x8_t b) {
    return vmulq_n_f16(vcvtq_f16_u16(vmovl_u8(b)), (__fp16)(1.0f / 255.0f));
}
static inline uint8x8_t rv_to_bytes(float16x8_t x) { /* below zero: 0, above one: 255 */
    return vqmovn_u16(vcvtaq_u16_f16(vmulq_n_f16(x, 255)));
}
/* first + step * (0, 1, 2, 3), and so on from there */
static inline float32x4_t rv_ramp(float first, float step, int i) {
    static const float four[4] = {0, 1, 2, 3};
    return vfmaq_n_f32(vdupq_n_f32(first), vaddq_f32(vld1q_f32(four), vdupq_n_f32((float)i)), step);
}
static inline float16x8_t rv_ramp8(float first, float step, int i) {
    return vcombine_f16(vcvt_f16_f32(rv_ramp(first, step, i)), vcvt_f16_f32(rv_ramp(first, step, i + 4)));
}

/* ---- the target ---- */
static inline rv_px rv_px_load(const uint8_t *p, int half) {
    rv_px v;
    if (half) {
        const float16x8x4_t h = vld4q_f16((const __fp16 *)p);
        v.c[0] = h.val[0], v.c[1] = h.val[1], v.c[2] = h.val[2], v.c[3] = h.val[3];
    } else {
        const uint8x8x4_t b = vld4_u8(p);
        v.c[0] = rv_of_bytes(b.val[2]), v.c[1] = rv_of_bytes(b.val[1]);
        v.c[2] = rv_of_bytes(b.val[0]), v.c[3] = rv_of_bytes(b.val[3]);
    }
    return v;
}
static inline void rv_px_store(uint8_t *p, int half, const rv_px *v) {
    if (half) {
        const float16x8x4_t h = {{v->c[0], v->c[1], v->c[2], v->c[3]}};
        vst4q_f16((__fp16 *)p, h);
    } else {
        const uint8x8x4_t b = {
            {rv_to_bytes(v->c[2]), rv_to_bytes(v->c[1]), rv_to_bytes(v->c[0]), rv_to_bytes(v->c[3])}};
        vst4_u8(p, b);
    }
}

/* ---- pictures ---- */
/* The four channels as malum_read has them: formats of one byte have it in each, those of two the second one in alpha */
static inline int rv_run_bytes(const RvTex *t) {
    if (t->alpha || !t->base || t->w < 1 || t->h < 1) return 0;
    switch (t->pf) {
    case 1:
    case 10:
        return 1;
    case 30:
        return 2;
    case 70:
    case 71:
    case 80:
    case 81:
        return 4;
    case 115:
        return 8;
    }
    return 0;
}
/* Texels first to last of a row, or between two rows (part: how much of the second), the edge goes on outside. In the order of
 * the picture's bytes. */
static void rv_run_line(const RvTex *t, int bytes, int y, float part, int first, int last, float16x4_t *to) {
    const int y1 = y + 1 < 0 ? 0 : y + 1 < t->h ? y + 1 : t->h - 1;
    y = y < 0 ? 0 : y < t->h ? y : t->h - 1;
    const uint8_t *a = t->base + (size_t)y * t->pitch, *b = t->base + (size_t)y1 * t->pitch;
    const __fp16 k = (__fp16)part, unit = (__fp16)(1.0f / 255.0f);
    for (int x = first; x <= last;) {
        if (x >= 0 && x + 1 < t->w && x < last && bytes >= 4) {
            float16x8_t v;
            if (bytes == 8) {
                v = vreinterpretq_f16_u8(vld1q_u8(a + (size_t)x * 8u));
                if (part > 0.0f) v = vfmaq_n_f16(v, vsubq_f16(vreinterpretq_f16_u8(vld1q_u8(b + (size_t)x * 8u)), v), k);
            } else {
                v = vcvtq_f16_u16(vmovl_u8(vld1_u8(a + (size_t)x * 4u)));
                if (part > 0.0f)
                    v = vfmaq_n_f16(v, vsubq_f16(vcvtq_f16_u16(vmovl_u8(vld1_u8(b + (size_t)x * 4u))), v), k);
                v = vmulq_n_f16(v, unit);
            }
            to[x - first] = vget_low_f16(v), to[x + 1 - first] = vget_high_f16(v);
            x += 2;
            continue;
        }
        const size_t at = (size_t)(x < 0 ? 0 : x < t->w ? x : t->w - 1);
        __fp16 v[4];
        if (bytes == 8) {
            __fp16 p[4], q[4];
            memcpy(p, a + at * 8u, 8), memcpy(q, b + at * 8u, 8);
            for (int c = 0; c < 4; ++c)
                v[c] = part > 0.0f ? p[c] + (q[c] - p[c]) * k : p[c];
        } else {
            for (int c = 0; c < 4; ++c) {
                const size_t byte = bytes == 4 ? at * 4u + (size_t)c : bytes == 1 ? at : at * 2u + (c == 3);
                v[c] = (__fp16)(((float)a[byte] + ((float)b[byte] - (float)a[byte]) * part) * (1.0f / 255.0f));
            }
        }
        to[x - first] = vld1_f16(v);
        ++x;
    }
}
/* n places of a picture along a row of it: u + du * i in its texels, all at the height v. Returns 0 if they are too far apart. */
static int rv_run_places(const RvTex *t, int bytes, float u, float du, float v, const float *within, int n, rv_texels to) {
    const float shift = t->linear ? 0.5f : 0.0f, last = u + du * (float)(n - 1);
    float low = u < last ? u : last, high = u < last ? last : u;
    if (within) low = rv_clampf(low, within[0], within[1]), high = rv_clampf(high, within[0], within[1]);
    if (!(low > -1e6f && high < 1e6f && v > -1e6f && v < 1e6f)) return 0;
    const int first = (int)rv_floorf(low - shift), end = (int)rv_floorf(high - shift) + 2; /* and one for rounding */
    if (end - first >= RV_RUN_LINE) return 0;
    v -= shift;
    const float y = rv_floorf(v), part = t->linear ? rv_floorf((v - y) * 256.0f + 0.5f) * (1.0f / 256.0f) : 0.0f;
    float16x4_t line[RV_RUN_LINE];
    rv_run_line(t, bytes, (int)y, part, first, end, line);
    for (int i = 0; i < n; i += 4) {
        float32x4_t s = rv_ramp(u, du, i);
        if (within) s = vminq_f32(vmaxq_f32(s, vdupq_n_f32(within[0])), vdupq_n_f32(within[1]));
        s = vsubq_f32(s, vdupq_n_f32(shift));
        const float32x4_t x = vrndmq_f32(s);
        int32_t at[4];
        vst1q_s32(at, vminq_s32(vmaxq_s32(vsubq_s32(vcvtq_s32_f32(x), vdupq_n_s32(first)), vdupq_n_s32(0)), vdupq_n_s32(end - first - 1)));
        if (!t->linear) {
            for (int k = 0; k < 4; ++k)
                vst1_f16(to[i + k], line[at[k]]);
            continue;
        }
        const float16x4_t f = vcvt_f16_f32(vmulq_n_f32(vrndaq_f32(vmulq_n_f32(vsubq_f32(s, x), 256.0f)), 1.0f / 256.0f));
#define RV_BETWEEN(K) vst1_f16(to[i + K], vfma_lane_f16(line[at[K]], vsub_f16(line[at[K] + 1], line[at[K]]), f, K))
        RV_BETWEEN(0);
        RV_BETWEEN(1);
        RV_BETWEEN(2);
        RV_BETWEEN(3);
#undef RV_BETWEEN
    }
    return 1;
}
/* from: the texels themselves, one for each pixel (rv_row_texels), or NULL */
static void rv_run_picture(const RvRaster *R, int stage, int in, float u, float v, float du, float dv, float pu, float pv,
                           const uint8_t *from, int n, RvRun *to) {
    const RvTex *t = stage ? &R->t1 : &R->t0;
    const int bytes = rv_run_bytes(t), count = (n + 7) / 8;
    int known = 0;
    if (from) {
        const size_t size = bytes == 8 ? 8u : 4u;
        const int whole = n / 8;
        for (int i = 0; i < whole; ++i)
            to->p[i] = rv_px_load(from + (size_t)i * 8u * size, bytes == 8);
        if (n & 7) {
            uint8_t rest[64] = {0};
            memcpy(rest, from + (size_t)whole * 8u * size, (size_t)(n & 7) * size);
            to->p[whole] = rv_px_load(rest, bytes == 8);
        }
        known = 1;
    } else if (bytes && dv == 0.0f && !t->around && (stage || !R->gradient || R->gradient == RV_COORD_CLAMP)) {
        const float w = t->normalized ? (float)t->w : 1.0f, h = t->normalized ? (float)t->h : 1.0f;
        const int held = !stage && R->gradient;
        const float within[2] = {R->within[0] * w, R->within[2] * w};
        rv_texels a;
        if ((size_t)(t->h - 1) * t->pitch + (size_t)t->w * (size_t)bytes <= t->len &&
            rv_run_places(t, bytes, u * w, du * w, (held ? rv_clampf(v, R->within[1], R->within[3]) : v) * h,
                          held ? within : NULL, n, a)) {
            const int swap = t->pf == 80u || t->pf == 81u;
            for (int i = 0; i < count; ++i) {
                const float16x8x4_t p = vld4q_f16(a[i * 8]);
                to->p[i] = (rv_px){{p.val[swap ? 2 : 0], p.val[1], p.val[swap ? 0 : 2], p.val[3]}};
            }
            known = 1;
        }
    }
    if (!known || in == RV_IN_SAR || in == RV_IN_SXR || in == RV_IN_ARA || in == RV_IN_ARX) {
        uint32_t c[RV_RUN];
        for (int i = 0; i < n; ++i)
            c[i] = rv_qc_input(R, in, t, stage ? R->hasT1 : R->hasT0, u + du * (float)i, v + dv * (float)i, pu, pv, stage, 0u);
        for (int i = n; i < count * 8; ++i)
            c[i] = 0u;
        for (int i = 0; i < count; ++i)
            to->p[i] = rv_px_load((const uint8_t *)(c + i * 8), 0);
        return;
    }
    const float16x8_t one = vdupq_n_f16(1);
    const int second = t->pf == 30u || t->pf == 31u ? 3 : 1;
    for (int i = 0; i < count; ++i) {
        rv_px *p = &to->p[i];
        if (bytes == 8)
            for (int c = 0; c < 4; ++c)
                p->c[c] = rv_sat8(p->c[c]);
        switch (in) {
        case RV_IN_XRG:
            p->c[3] = one;
            break;
        case RV_IN_ALP:
            p->c[0] = p->c[1] = p->c[2] = p->c[3];
            break;
        case RV_IN_RED:
            p->c[1] = p->c[2] = p->c[3] = p->c[0];
            break;
        case RV_IN_GRN:
            p->c[0] = p->c[1] = p->c[2] = p->c[3] = p->c[second];
            break;
        case RV_IN_BLU:
            p->c[0] = p->c[1] = p->c[3] = p->c[2];
            break;
        case RV_IN_INV:
            for (int c = 0; c < 4; ++c)
                p->c[c] = vsubq_f16(one, p->c[c]);
            break;
        case RV_IN_AAA1:
            p->c[0] = p->c[1] = p->c[2] = p->c[3], p->c[3] = one;
            break;
        case RV_IN_RRR1:
            p->c[1] = p->c[2] = p->c[0], p->c[3] = one;
            break;
        case RV_IN_RRRG:
            p->c[3] = p->c[second], p->c[1] = p->c[2] = p->c[0];
            break;
        default:
            break;
        }
    }
}

/* ---- shapes: how much of each pixel they cover, as in rv_qc_input ---- */
/* rv_supercircle_coverage for four pixels, in the same steps */
static inline float32x4_t rv_corner4(const float *K, float32x4_t x, float32x4_t y, float pu, float pv) {
    const float32x4_t zero = vdupq_n_f32(0), one = vdupq_n_f32(1);
    const uint32x4_t upper = vcltq_f32(x, y);
    const float32x4_t low = vminq_f32(x, y), high = vmaxq_f32(x, y);
    const float32x4_t far = vsqrtq_f32(vfmaq_f32(vmulq_f32(x, x), y, y));
    const float32x4_t over = vdivq_f32(one, vmaxq_f32(high, vdupq_n_f32(1e-9f))), t = vmulq_f32(low, over);
    float32x4_t p = vfmaq_n_f32(vdupq_n_f32(RV_CORNER_5), t, RV_CORNER_6);
    float32x4_t d = vfmaq_n_f32(vdupq_n_f32(5 * RV_CORNER_5), t, 6 * RV_CORNER_6);
    p = vfmaq_f32(vdupq_n_f32(RV_CORNER_4), p, t), d = vfmaq_f32(vdupq_n_f32(4 * RV_CORNER_4), d, t);
    p = vfmaq_f32(vdupq_n_f32(RV_CORNER_3), p, t), d = vfmaq_f32(vdupq_n_f32(3 * RV_CORNER_3), d, t);
    p = vfmaq_f32(vdupq_n_f32(RV_CORNER_2), p, t), d = vfmaq_f32(vdupq_n_f32(2 * RV_CORNER_2), d, t);
    const float32x4_t edge = vdivq_f32(one, vfmaq_f32(one, p, vmulq_f32(t, t)));
    const float32x4_t turn = vmulq_f32(vmulq_f32(d, t), vmulq_f32(vmulq_f32(edge, edge), over));
    const float32x4_t per = vdivq_f32(one, vmaxq_f32(far, vdupq_n_f32(1e-9f)));
    float32x4_t field = vsubq_f32(far, edge);
    float32x4_t a = vfmaq_f32(turn, low, per), b = vfmsq_f32(vmulq_f32(high, per), t, turn);
    if (K[0] > 0.0f || K[1] > 0.0f) {
        const float32x4_t part = vbslq_f32(upper, vdupq_n_f32(K[0]), vdupq_n_f32(K[1])), middle = vdupq_n_f32(RV_CORNER_MIDDLE);
        const float32x4_t ca = vmaxq_f32(vsubq_f32(low, middle), zero), cb = vmaxq_f32(vsubq_f32(high, middle), zero);
        const float32x4_t r = vsqrtq_f32(vfmaq_f32(vmulq_f32(ca, ca), cb, cb)), pr = vdivq_f32(one, vmaxq_f32(r, vdupq_n_f32(1e-9f)));
        field = vfmaq_f32(field, vsubq_f32(vsubq_f32(r, vdupq_n_f32(RV_CORNER_ROUND)), field), part);
        a = vfmaq_f32(a, vfmsq_f32(vmulq_f32(ca, pr), a, one), part), b = vfmaq_f32(b, vfmsq_f32(vmulq_f32(cb, pr), b, one), part);
    }
    a = vabsq_f32(a), b = vabsq_f32(b);
    const float32x4_t step = vfmaq_n_f32(vmulq_n_f32(vbslq_f32(upper, a, b), pu), vbslq_f32(upper, b, a), pv);
    return rv_sat4(vsubq_f32(vdupq_n_f32(0.5f), vdivq_f32(field, vmaxq_f32(step, vdupq_n_f32(RV_CORNER_LEAST_STEP)))));
}
static inline float32x4_t rv_cover4(int in, const float *K, float32x4_t u, float32x4_t v, float pu, float pv) {
    const float32x4_t zero = vdupq_n_f32(0), one = vdupq_n_f32(1), half = vdupq_n_f32(0.5f);
    const float32x4_t x = vabsq_f32(u), y = vabsq_f32(v);
    if (in == RV_IN_REF) {
        const float p = pu > pv ? pu : pv;
        return rv_sat4(vfmsq_n_f32(half, vsubq_f32(vmaxq_f32(x, y), one), 1.0f / (p > 1e-4f ? p : 1e-4f)));
    }
    if (in == RV_IN_SQR) {
        const float32x4_t a = rv_sat4(vfmaq_n_f32(half, vsubq_f32(one, x), 1.0f / pu));
        return vmulq_f32(a, rv_sat4(vfmaq_n_f32(half, vsubq_f32(one, y), 1.0f / pv)));
    }
    if (in == RV_IN_SUP) return rv_corner4(K, x, y, pu, pv);
    const float32x4_t r = vsqrtq_f32(vfmaq_f32(vmulq_f32(x, x), y, y));
    const uint32x4_t there = vcgtq_f32(r, zero);
    const float32x4_t slope = vdivq_f32(vfmaq_n_f32(vmulq_n_f32(x, pu), y, pv), vbslq_f32(there, r, one));
    if (in == RV_IN_CIR) {
        const float32x4_t p = vmaxq_f32(vbslq_f32(there, slope, vdupq_n_f32(pu + pv)), vdupq_n_f32(1e-9f));
        return rv_sat4(vaddq_f32(vdivq_f32(vsubq_f32(one, r), p), half));
    }
    return zero;
}
static inline int rv_run_held(const RvRaster *R, int stage, int in) {
    return !stage && R->gradient == RV_COORD_CLAMP && (in == RV_IN_CIR || in == RV_IN_SUP);
}
static inline int rv_run_shape(const RvRaster *R, int stage, int in, float pu, float pv) {
    if (rv_run_held(R, stage, in)) return !R->turned[stage];
    if (RV_IN_UNEVEN(in)) return !(R->gradient && !stage);
    return !R->turned[stage] && !(R->gradient && !stage) &&
           (in == RV_IN_CIR || in == RV_IN_SUP || in == RV_IN_REF ||
            (in == RV_IN_SQR && pu > 1e-9f && pv > 1e-9f));
}
static void rv_run_cover(const RvRaster *R, int stage, int in, float u, float v, float du, float dv, float pu, float pv, int n,
                         float16x8_t *to) {
    const float *K = R->stArg[stage];
    if (RV_IN_UNEVEN(in)) {
        float beside[4], other[4], c[RV_RUN];
        rv_beside(R, stage, u, v, beside);
        for (int k = 0; k < 4; ++k) /* in the next column it is the pixel on the left */
            other[k] = k < 2 ? -beside[k] : beside[k];
#define RV_COVER(I) rv_uneven_coverage(in == RV_IN_UES, K, u + du * (float)(I), v + dv * (float)(I), (I) & 1 ? other : beside)
        /* no dents here either: from both ends only as far as to the inside */
        int first = 0, last = n - 1;
        while (first < n && (c[first] = RV_COVER(first)) < 0.998f)
            ++first;
        while (last > first && (c[last] = RV_COVER(last)) < 0.998f)
            --last;
#undef RV_COVER
        for (int i = first; i <= last; ++i)
            c[i] = 1.0f;
        for (int i = n; i < (n + 7) / 8 * 8; ++i)
            c[i] = 0.0f;
        for (int i = 0; i < n; i += 8)
            to[i / 8] = vcombine_f16(vcvt_f16_f32(vld1q_f32(c + i)), vcvt_f16_f32(vld1q_f32(c + i + 4)));
        return;
    }
    if (in == RV_IN_SUP) {
        /* From both ends only as far as to the inside, as this shape has no dents either. The pixels before that are done whole
         * fours at a time, and rv_corner_inside says in a few steps that a line is all inside. */
        int first = 0, last = (n - 1) / 4;
        float c[RV_RUN];
        const float end = (float)(n - 1);
        if (rv_corner_inside(u, v, pu + pv) && rv_corner_inside(u + du * end, v + dv * end, pu + pv)) {
            for (int i = 0; i < n; i += 8)
                to[i / 8] = vdupq_n_f16(1);
            return;
        }
        for (int i = 0; i < (n + 7) / 8 * 2; ++i)
            vst1q_f32(c + 4 * i, vdupq_n_f32(1));
        if (rv_corner_small(pu, pv)) {
            for (int i = 0; i < n; ++i)
                c[i] = rv_near_corner(R, stage, u + du * (float)i, v + dv * (float)i);
            last = -1;
        }
        for (int more = 1; more && first <= last; ++first) {
            const float32x4_t q = rv_cover4(in, K, rv_ramp(u, du, 4 * first), rv_ramp(v, dv, 4 * first), pu, pv);
            vst1q_f32(c + 4 * first, q), more = vgetq_lane_f32(q, 3) < 1.0f;
        }
        for (int more = 1; more && last >= first; --last) {
            const float32x4_t q = rv_cover4(in, K, rv_ramp(u, du, 4 * last), rv_ramp(v, dv, 4 * last), pu, pv);
            vst1q_f32(c + 4 * last, q), more = vgetq_lane_f32(q, 0) < 1.0f;
        }
        for (int i = 0; i < n; i += 8)
            to[i / 8] = vcombine_f16(vcvt_f16_f32(vld1q_f32(c + i)), vcvt_f16_f32(vld1q_f32(c + i + 4)));
        return;
    }
    if (in == RV_IN_CIR || in == RV_IN_SQR) {
        /* all of a line is inside if both of its ends are: these shapes have no dents */
        const float end = (float)(n - 1);
        const float us[4] = {u, u + du * end, u, u}, vs[4] = {v, v + dv * end, v, v};
        if (vminvq_f32(rv_cover4(in, K, vld1q_f32(us), vld1q_f32(vs), pu, pv)) >= 1.0f) {
            for (int i = 0; i < n; i += 8)
                to[i / 8] = vdupq_n_f16(1);
            return;
        }
    }
    for (int i = 0; i < n; i += 8)
        to[i / 8] = vcombine_f16(vcvt_f16_f32(rv_cover4(in, K, rv_ramp(u, du, i), rv_ramp(v, dv, i), pu, pv)),
                                 vcvt_f16_f32(rv_cover4(in, K, rv_ramp(u, du, i + 4), rv_ramp(v, dv, i + 4), pu, pv)));
}

typedef struct {
    float u, v, du, dv, pu, pv;
    const uint8_t *from;
} RvStage; /* the place of a run's first pixel in an image, and its change from pixel to pixel */

/* The same with the rectangle that image 0 is held in: exactly on the edge of the shape, next to the rectangle's sides and
 * beyond them. Elsewhere there is no difference. */
static void rv_run_shapes(const RvRaster *R, int stage, int in, const RvStage *s, int n, float16x8_t *to) {
    rv_run_cover(R, stage, in, s->u, s->v, s->du, s->dv, s->pu, s->pv, n, to);
    if (!rv_run_held(R, stage, in)) return;
    const float left = R->within[0] + s->pu, right = R->within[2] - s->pu;
    const float top = R->within[1] + s->pv, bottom = R->within[3] - s->pv;
    __fp16 *c = (__fp16 *)to;
    float before = (float)c[0];
    for (int i = 0; i < n; ++i) {
        const float now = (float)c[i], after = i + 1 < n ? (float)c[i + 1] : now;
        const int edge = now != before || now != after || (now > 0.0f && now < 1.0f);
        before = now;
        const float u = s->u + s->du * (float)i, v = s->v + s->dv * (float)i;
        if (edge || u < left || u > right || v < top || v > bottom) c[i] = (__fp16)rv_held_corner(R, in, u, v);
    }
}
static void rv_run_input(const RvRaster *R, int stage, int in, const RvStage *s, int n, const RvRun *before, RvRun *to) {
    const int count = (n + 7) / 8;
    if (in == RV_IN_DST) {
        *to = *before;
        for (int i = 0; i < count; ++i)
            for (int c = 0; c < 4; ++c)
                to->p[i].c[c] = rv_sat8(to->p[i].c[c]);
    } else if (RV_IN_TEXTURED(in) && (stage ? R->hasT1 : R->hasT0)) {
        rv_run_picture(R, stage, in, s->u, s->v, s->du, s->dv, s->pu, s->pv, s->from, n, to);
    } else if (rv_run_shape(R, stage, in, s->pu, s->pv)) {
        float16x8_t m[RV_RUN / 8];
        rv_run_shapes(R, stage, in, s, n, m);
        for (int i = 0; i < count; ++i)
            to->p[i] = (rv_px){{m[i], m[i], m[i], m[i]}};
    } else {
        uint32_t c[RV_RUN];
        for (int i = 0; i < n; ++i)
            c[i] = rv_qc_input(R, in, stage ? &R->t1 : &R->t0, stage ? R->hasT1 : R->hasT0, s->u + s->du * (float)i,
                               s->v + s->dv * (float)i, s->pu, s->pv, stage, 0u);
        for (int i = n; i < count * 8; ++i)
            c[i] = 0u;
        for (int i = 0; i < count; ++i)
            to->p[i] = rv_px_load((const uint8_t *)(c + i * 8), 0);
    }
}
/* The same, but only its alpha */
static void rv_run_mask(const RvRaster *R, int stage, int in, const RvStage *s, int n, const RvRun *before, float16x8_t *to) {
    if (!RV_IN_TEXTURED(in) && rv_run_shape(R, stage, in, s->pu, s->pv)) {
        rv_run_shapes(R, stage, in, s, n, to);
        return;
    }
    RvRun all;
    rv_run_input(R, stage, in, s, n, before, &all);
    for (int i = 0; i < (n + 7) / 8; ++i)
        to[i] = all.p[i].c[3];
}

/* ---- blurs: rv_blur_pixel for a run of n pixels from the place s on. Returns 0 if it has to be done pixel by pixel. ---- */
/* A layer's shadow is blurred along rows or along columns, a texel for each pixel and from the middle of a texel. So the places
 * that rv_narrow_blur_pixel reads are the same parts of the same texels for the whole run: a filter with a weight for each
 * texel, the same on both sides. */
enum { RV_SHADOW_REACH = 16 };
/* The weights of the texel itself and of those on each side. Returns how far it reaches, or -1 if that isn't the way of it. */
static int rv_shadow_filter(const RvShadowTaps *taps, int down, float size, float *weight) {
    int reach = 0;
    for (int i = 0; i <= RV_SHADOW_REACH; ++i)
        weight[i] = 0.0f;
    for (int i = 0; i < taps->count; ++i) {
        const float place = __builtin_fabsf(taps->at[i][down] * size);
        if (!(place < (float)(RV_SHADOW_REACH - 1))) return -1;
        const int from = (int)place;
        const float part = rv_floorf((place - (float)from) * 256.0f + 0.5f) * (1.0f / 256.0f);
        weight[from] += taps->weight[i] * (1.0f - part);
        weight[from + 1] += taps->weight[i] * part;
        if (from + 1 > reach) reach = from + 1;
    }
    weight[0] *= 2.0f; /* read from both sides */
    return reach;
}
/* count texels: the sum of weight times the texels step bytes before and after each. The bytes of a picture count 0 to 255. */
static inline void rv_shadow_sum(const uint8_t *from, ptrdiff_t step, const ptrdiff_t *up, const ptrdiff_t *down, const float *weight,
                                 int reach, int half, int count, float16x4_t *to) {
    const size_t size = half ? 8u : 4u;
    for (int i = 0; i < count; i += 4) {
        const uint8_t *p = from + (size_t)i * size;
        float16x8_t a, b;
        if (half)
            a = vld1q_f16((const __fp16 *)p), b = vld1q_f16((const __fp16 *)(p + 16));
        else {
            const uint8x16_t c = vld1q_u8(p);
            a = vcvtq_f16_u16(vmovl_u8(vget_low_u8(c))), b = vcvtq_f16_u16(vmovl_high_u8(c));
        }
        a = vmulq_n_f16(a, (__fp16)weight[0]), b = vmulq_n_f16(b, (__fp16)weight[0]);
        for (int k = 1; k <= reach; ++k) {
            const uint8_t *one = p + (up ? up[k] : -k * step), *other = p + (down ? down[k] : k * step);
            const __fp16 w = (__fp16)weight[k];
            if (half) {
                a = vfmaq_n_f16(a, vaddq_f16(vld1q_f16((const __fp16 *)one), vld1q_f16((const __fp16 *)other)), w);
                b = vfmaq_n_f16(b, vaddq_f16(vld1q_f16((const __fp16 *)(one + 16)), vld1q_f16((const __fp16 *)(other + 16))), w);
            } else {
                const uint8x16_t x = vld1q_u8(one), y = vld1q_u8(other);
                a = vfmaq_n_f16(a, vcvtq_f16_u16(vaddl_u8(vget_low_u8(x), vget_low_u8(y))), w);
                b = vfmaq_n_f16(b, vcvtq_f16_u16(vaddl_high_u8(x, y)), w);
            }
        }
        to[i] = vget_low_f16(a), to[i + 1] = vget_high_f16(a);
        to[i + 2] = vget_low_f16(b), to[i + 3] = vget_high_f16(b);
    }
}
/* n texels of a row from the column first on; the edge goes on outside */
static void rv_shadow_row(const uint8_t *row, int w, int size, int first, int n, uint8_t *to) {
    int i = 0;
    for (; i < n && first + i < 0; ++i)
        memcpy(to + (size_t)(i * size), row, (size_t)size);
    const int inside = first + n < w ? n : w - first;
    if (inside > i) memcpy(to + (size_t)(i * size), row + (size_t)((first + i) * size), (size_t)((inside - i) * size)), i = inside;
    for (; i < n; ++i)
        memcpy(to + (size_t)(i * size), row + (size_t)((w - 1) * size), (size_t)size);
}
static int rv_run_blur(const RvRaster *R, const RvStage *s, int n, RvRun *to) {
    const RvTex *t = &R->t0;
    const int size = rv_run_bytes(t), half = size == 8, w = t->w, h = t->h;
    RvShadowTaps taps;
    if (!R->blurNarrow || (size != 4 && size != 8) || !t->linear || t->around || t->alphaOnly || !t->normalized || n < 1 || n > RV_RUN) return 0;
    if (s->dv != 0.0f || (size_t)(h - 1) * t->pitch + (size_t)w * (size_t)size > t->len || !rv_shadow_taps(R, &taps)) return 0;
    /* from the middle of a texel to the middle of the next: nearer than the 256 steps of a filter can tell */
    const float x = s->u * (float)w - 0.5f, y = s->v * (float)h - 0.5f, last = x + s->du * (float)w * (float)(n - 1);
    if (!(x > -1e5f && x < 1e5f && y > -1e5f && y < 1e5f)) return 0;
    const float column = rv_floorf(x + 0.5f), line = rv_floorf(y + 0.5f), near = 1.0f / 512.0f;
    if (__builtin_fabsf(x - column) > near || __builtin_fabsf(y - line) > near || !(__builtin_fabsf(last - column - (float)(n - 1)) <= near)) return 0;
    int across = 1, down = 1;
    for (int i = 0; i < taps.count; ++i) {
        across &= __builtin_fabsf(taps.at[i][1] * (float)h) <= near;
        down &= __builtin_fabsf(taps.at[i][0] * (float)w) <= near;
    }
    if (!across && !down) return 0;
    float weight[RV_SHADOW_REACH + 1];
    const int reach = rv_shadow_filter(&taps, !across, (float)(across ? w : h), weight);
    if (reach < 0) return 0;
    const int first = (int)column, row = (int)line, middle = row < 0 ? 0 : row < h ? row : h - 1, count = (n + 7) / 8;
    float16x4_t sum[RV_RUN];
    if (across) {
        const uint8_t *from = t->base + (size_t)middle * t->pitch + (ptrdiff_t)(first - reach) * size;
        uint8_t whole[(RV_RUN + 2 * RV_SHADOW_REACH) * 8];
        if (first < reach || first + count * 8 + reach > w) {
            rv_shadow_row(t->base + (size_t)middle * t->pitch, w, size, first - reach, count * 8 + 2 * reach, whole);
            from = whole;
        }
        rv_shadow_sum(from + (size_t)(reach * size), size, NULL, NULL, weight, reach, half, count * 8, sum);
    } else {
        /* beside the picture each pixel is as the one on its edge */
        const int left = first < 0 ? 0 : first < w ? first : w - 1, right = first + n - 1 < 0 ? 0 : first + n - 1 < w ? first + n - 1 : w - 1;
        const int wide = right - left + 1, skip = left - first;
        float16x4_t inside[RV_RUN];
        ptrdiff_t above[RV_SHADOW_REACH + 1], below[RV_SHADOW_REACH + 1];
        const uint8_t *from = t->base + (size_t)middle * t->pitch + (size_t)(left * size);
        uint8_t copy[(2 * RV_SHADOW_REACH + 1) * RV_RUN * 8];
        const int block = (wide + 3) / 4 * 4, room = left + block <= w;
        for (int k = 0; k <= reach; ++k) {
            const int a = row - k < 0 ? 0 : row - k < h ? row - k : h - 1, b = row + k < 0 ? 0 : row + k < h ? row + k : h - 1;
            if (room)
                above[k] = (ptrdiff_t)(a - middle) * (ptrdiff_t)t->pitch, below[k] = (ptrdiff_t)(b - middle) * (ptrdiff_t)t->pitch;
            else { /* four at a time would go beyond the end of the row */
                above[k] = (ptrdiff_t)(2 * k) * RV_RUN * 8, below[k] = k ? above[k] - RV_RUN * 8 : 0;
                rv_shadow_row(t->base + (size_t)a * t->pitch, w, size, left, block, copy + above[k]);
                if (k) rv_shadow_row(t->base + (size_t)b * t->pitch, w, size, left, block, copy + below[k]);
            }
        }
        const int straight = skip == 0 && wide == n && block <= count * 8;
        rv_shadow_sum(room ? from : copy, 0, above, below, weight, reach, half, block, straight ? sum : inside);
        for (int i = straight ? n : 0; i < count * 8; ++i) {
            const int k = i - skip;
            sum[i] = straight ? sum[n - 1] : inside[k < 0 ? 0 : k < wide ? k : wide - 1];
        }
    }
    const int swap = t->pf == 80u || t->pf == 81u;
    const __fp16 alpha = half ? 1 : (__fp16)(1.0f / 255.0f), color = (__fp16)((half ? 1.0f : 1.0f / 255.0f) * R->blurEdr);
    for (int i = 0; i < count; ++i) {
        const float16x8x4_t p = vld4q_f16((const __fp16 *)(sum + i * 8));
        to->p[i] = (rv_px){{rv_sat8(vmulq_n_f16(p.val[swap ? 2 : 0], color)), rv_sat8(vmulq_n_f16(p.val[1], color)),
                            rv_sat8(vmulq_n_f16(p.val[swap ? 0 : 2], color)), rv_sat8(vmulq_n_f16(p.val[3], alpha))}};
    }
    return 1;
}

/* ---- functions of colors, as rv_texfn and rv_vcm_m ---- */
typedef struct {
    float32x4_t c[4];
} rv_px4;
static inline rv_px4 rv_px_part(const rv_px *p, int high) {
    rv_px4 q;
    for (int c = 0; c < 4; ++c)
        q.c[c] = high ? vcvt_high_f32_f16(p->c[c]) : vcvt_f32_f16(vget_low_f16(p->c[c]));
    return q;
}
static inline rv_px rv_px_whole(const rv_px4 *a, const rv_px4 *b) {
    rv_px p;
    for (int c = 0; c < 4; ++c)
        p.c[c] = vcvt_high_f16_f32(vcvt_f16_f32(a->c[c]), b->c[c]);
    return p;
}
static inline rv_px4 rv_matrix4(const float *M, float P0, float P1, rv_px4 s, float32x4_t much) {
    const float32x4_t part = vdivq_f32(vdupq_n_f32(1), vmaxq_f32(s.c[3], vdupq_n_f32(1e-6f)));
    const float32x4_t r = vmulq_f32(s.c[0], part), g = vmulq_f32(s.c[1], part), b = vmulq_f32(s.c[2], part);
    float32x4_t o[4];
    for (int k = 0; k < 4; ++k) {
        o[k] = vfmaq_n_f32(vdupq_n_f32(M[16 + k]), r, M[k]);
        o[k] = vfmaq_n_f32(o[k], g, M[4 + k]);
        o[k] = vfmaq_n_f32(o[k], b, M[8 + k]);
        o[k] = vfmaq_n_f32(o[k], s.c[3], M[12 + k]);
    }
    const float32x4_t a = vmulq_f32(rv_sat4(o[3]), much);
    if (P0 > 0.0f && P1 > 0.0f) {
        const float32x4_t most = vmaxq_f32(vmaxq_f32(o[0], o[1]), o[2]);
        const float32x4_t less = vbslq_f32(vcgtq_f32(most, vdupq_n_f32(P0)), vdivq_f32(vdupq_n_f32(P0), vmaxq_f32(most, vdupq_n_f32(P0))), vdupq_n_f32(1));
        for (int k = 0; k < 3; ++k)
            o[k] = vmulq_f32(o[k], less);
    } else if (P0 > 0.0f) {
        for (int k = 0; k < 3; ++k)
            o[k] = vminq_f32(o[k], vdupq_n_f32(P0));
    }
    rv_px4 to;
    for (int k = 0; k < 3; ++k) /* from 0 to the alpha */
        to.c[k] = vmulq_f32(rv_sat4(o[k]), a);
    to.c[3] = a;
    return to;
}
static void rv_run_matrix(const float *M, float P0, float P1, RvRun *s, const float16x8_t *much, int count) {
    for (int i = 0; i < count; ++i) {
        const rv_px4 a = rv_matrix4(M, P0, P1, rv_px_part(&s->p[i], 0), vcvt_f32_f16(vget_low_f16(much[i])));
        const rv_px4 b = rv_matrix4(M, P0, P1, rv_px_part(&s->p[i], 1), vcvt_high_f32_f16(much[i]));
        s->p[i] = rv_px_whole(&a, &b);
    }
}
static inline rv_px4 rv_function4(const RvRaster *R, rv_px4 s, float32x4_t t) {
    const float *k = R->tfArg;
    const float32x4_t r = s.c[0], g = s.c[1], b = s.c[2], a = s.c[3], zero = vdupq_n_f32(0);
    rv_px4 o = s;
    switch (R->texFn) {
    case RV_TF_LUMC: {
        const float32x4_t part = vdivq_f32(vdupq_n_f32(1), vmaxq_f32(a, vdupq_n_f32(1e-4f)));
        const float32x4_t l = rv_sat4(vmulq_f32(vfmaq_n_f32(vfmaq_n_f32(vmulq_n_f32(r, 0.2126f), g, 0.7152f), b, 0.0722f), part));
        float32x4_t y = vfmaq_n_f32(vdupq_n_f32(k[1]), l, k[0]);
        y = vfmaq_f32(vdupq_n_f32(k[2]), y, l);
        y = vmulq_f32(rv_sat4(vfmaq_f32(vdupq_n_f32(k[3]), y, l)), a);
        for (int c = 0; c < 3; ++c) {
            const float32x4_t u = vmulq_f32(vmulq_f32(s.c[c], part), a);
            o.c[c] = rv_sat4(vfmaq_f32(u, vsubq_f32(y, u), t));
        }
        break;
    }
    case RV_TF_CM3:
    case RV_TF_CM3NB:
        for (int c = 0; c < 3; ++c) {
            float32x4_t x = vfmaq_n_f32(vfmaq_n_f32(vmulq_n_f32(r, k[c]), g, k[3 + c]), b, k[6 + c]);
            if (R->texFn == RV_TF_CM3) x = vmulq_f32(vfmaq_n_f32(x, a, k[9 + c]), t);
            o.c[c] = rv_sat4(x);
        }
        if (R->texFn == RV_TF_CM3) o.c[3] = vmulq_f32(a, t);
        break;
    case RV_TF_SDRN: {
        if (!(k[1] > 0.0f)) break;
        const float32x4_t least = vdupq_n_f32(1e-4f), rgb = vmaxq_f32(vmaxq_f32(r, g), b);
        float32x4_t less;
        if (k[0] == 1.0f)
            less = vdivq_f32(a, vmaxq_f32(vmaxq_f32(rgb, a), least));
        else {
            const float32x4_t part = vdivq_f32(vdupq_n_f32(1), vmaxq_f32(a, least)), most = vmulq_f32(rgb, part);
            const uint32x4_t over = vandq_u32(vcgtq_f32(most, vdupq_n_f32(k[0])), vcgtq_f32(most, zero));
            less = vmulq_f32(vbslq_f32(over, vdivq_f32(vdupq_n_f32(k[0]), vbslq_f32(over, most, vdupq_n_f32(1))), vdupq_n_f32(1)),
                             vmulq_f32(part, a));
        }
        for (int c = 0; c < 3; ++c)
            o.c[c] = rv_sat4(vmulq_f32(s.c[c], less));
        break;
    }
    case RV_TF_GAIN: {
        const float much = !R->tfArgOk ? 1.0f : k[0] < 0.0f ? 0.0f : k[0];
        for (int c = 0; c < 3; ++c)
            o.c[c] = vminq_f32(vmulq_n_f32(s.c[c], much), a);
        break;
    }
    default:
        break;
    }
    return o;
}

/* ---- the draws ---- */
static int rv_reads_target(const RvRaster *R, const RvTex *t, int has);
static int rv_run_can(const RvRaster *R) {
    const int half = R->dstPf == 115u && !R->dstAlpha;
    if (!R->runs || (!half && R->dstPf != 80u && R->dstPf != 81u)) return 0;
    if (R->sdfPath || R->fs == RV_FS_GLASS_WHOLE || R->texFn == RV_TF_CM4) return 0;
    if (R->blendFn != RV_BF_NONE && R->blendFn != RV_BF_VCM && R->blendFn != RV_BF_ADC) return 0;
    /* a run is read before it is written */
    if (rv_reads_target(R, &R->t0, R->hasT0) || rv_reads_target(R, &R->t1, R->hasT1)) return 0;
    switch (R->fs) {
    case RV_FS_COLOR:
    case RV_FS_TEX:
    case RV_FS_TEX_ALPHA:
    case RV_FS_TEX_MASK:
    case RV_FS_QC:
    case RV_FS_SHADOW_ALPHA:
    case RV_FS_BLUR:
        return 1;
    }
    return 0;
}

static inline float16x8_t rv_factor8(int f, float16x8_t s, float16x8_t d, float16x8_t sa, float16x8_t da) {
    const float16x8_t one = vdupq_n_f16(1);
    switch (f) {
    case 0:
        return vdupq_n_f16(0);
    case 2:
        return s;
    case 3:
        return vsubq_f16(one, s);
    case 4:
        return sa;
    case 5:
        return vsubq_f16(one, sa);
    case 6:
        return d;
    case 7:
        return vsubq_f16(one, d);
    case 8:
        return da;
    case 9:
        return vsubq_f16(one, da);
    case 10:
        return vminq_f16(sa, vsubq_f16(one, da));
    default:
        return one;
    }
}
static inline float16x8_t rv_blend8(int op, float16x8_t s, float16x8_t d) {
    switch (op) {
    case 1:
        return rv_sat8(vsubq_f16(s, d));
    case 2:
        return rv_sat8(vsubq_f16(d, s));
    case 3:
        return rv_sat8(vminq_f16(s, d));
    case 4:
        return rv_sat8(vmaxq_f16(s, d));
    default:
        return rv_sat8(vaddq_f16(s, d));
    }
}
static inline rv_px rv_run_blend(const RvRaster *R, const rv_px *s, const rv_px *d) {
    const float16x8_t one = vdupq_n_f16(1);
    rv_px o;
    if (R->blendFn == RV_BF_ADC) {
        for (int c = 0; c < 4; ++c)
            o.c[c] = vminq_f16(vaddq_f16(s->c[c], d->c[c]), one);
    } else if (R->plusD) {
        const float16x8_t a = vminq_f16(vaddq_f16(s->c[3], d->c[3]), one);
        const uint16x8_t none = vceqq_f16(s->c[3], vdupq_n_f16(0));
        for (int c = 0; c < 3; ++c) {
            const float16x8_t x = vsubq_f16(vsubq_f16(a, vsubq_f16(s->c[3], s->c[c])), vsubq_f16(d->c[3], d->c[c]));
            o.c[c] = vbslq_f16(none, d->c[c], rv_sat8(x));
        }
        o.c[3] = vbslq_f16(none, d->c[3], a);
    } else if (!R->blendOn) {
        return *s;
    } else if (rv_source_over(R)) {
        const float16x8_t keep = vsubq_f16(one, s->c[3]);
        for (int c = 0; c < 4; ++c)
            o.c[c] = vfmaq_f16(s->c[c], d->c[c], keep);
    } else {
        for (int c = 0; c < 4; ++c) {
            const int from = c < 3 ? R->sRGB : R->sA, to = c < 3 ? R->dRGB : R->dA;
            o.c[c] = rv_blend8(c < 3 ? R->opRGB : R->opA,
                               vmulq_f16(s->c[c], rv_factor8(from, s->c[c], d->c[c], s->c[3], d->c[3])),
                               vmulq_f16(d->c[c], rv_factor8(to, s->c[c], d->c[c], s->c[3], d->c[3])));
        }
    }
    return o;
}

typedef struct {
    RvStage at[2];
    float color[4], change[4]; /* of the first pixel, and from pixel to pixel */
    int even;                  /* the color doesn't change */
} RvRunRow;

/* The color of n pixels before blending. Returns 0 if nothing is to be drawn. */
static int rv_run_source(const RvRaster *R, const RvRunRow *w, int n, const RvRun *before, RvRun *s) {
    const int count = (n + 7) / 8;
    const float16x8_t one = vdupq_n_f16(1);
    const RvStage *a = &w->at[0], *b = &w->at[1];
    RvRun color;
    float16x8_t m[RV_RUN / 8];
    const int white = w->even && w->color[0] >= 1.0f && w->color[1] >= 1.0f && w->color[2] >= 1.0f && w->color[3] >= 1.0f;
    for (int i = 0; i < count; ++i)
        for (int c = 0; c < 4; ++c)
            color.p[i].c[c] = w->even ? vdupq_n_f16((__fp16)rv_satf(w->color[c])) : rv_sat8(rv_ramp8(w->color[c], w->change[c], i * 8));
#define RV_EACH(I, C) for (int I = 0; I < count; ++I) for (int C = 0; C < 4; ++C)
    int in0 = R->qcIn0, in1 = R->qcIn1;
    switch (R->fs) {
    case RV_FS_COLOR:
        *s = color;
        return 1;
    case RV_FS_BLUR:
        if (!rv_run_blur(R, a, n, s)) {
            uint32_t p[RV_RUN] = {0};
            for (int i = 0; i < n; ++i)
                p[i] = rv_blur_pixel(R, a->u + a->du * (float)i, a->v + a->dv * (float)i);
            for (int i = 0; i < count; ++i)
                s->p[i] = rv_px_load((const uint8_t *)(p + i * 8), 0);
        }
        return 1;
    case RV_FS_SHADOW_ALPHA:
        rv_run_input(R, 0, RV_IN_SRC, a, n, before, s);
        for (int i = 0; i < count; ++i)
            s->p[i].c[0] = s->p[i].c[1] = s->p[i].c[2] = vdupq_n_f16(0);
        return 1;
    case RV_FS_TEX:
    case RV_FS_TEX_ALPHA:
    case RV_FS_TEX_MASK:
        in0 = R->fs == RV_FS_TEX_ALPHA ? RV_IN_ALP : RV_IN_SRC, in1 = RV_IN_SRC;
        rv_run_input(R, 0, in0, a, n, before, s);
        if (R->fs == RV_FS_TEX_MASK && R->hasT1) {
            rv_run_mask(R, 1, in1, b, n, before, m);
            RV_EACH(i, c) s->p[i].c[c] = vmulq_f16(s->p[i].c[c], m[i]);
        }
        if (!white) RV_EACH(i, c) s->p[i].c[c] = vmulq_f16(s->p[i].c[c], color.p[i].c[c]);
        return 1;
    default:
        break;
    }
    if (R->texFn == RV_TF_CMA) {
        for (int i = 0; i < count; ++i)
            for (int c = 0; c < 4; ++c)
                s->p[i].c[c] = c < 3 ? vmulq_f16(color.p[i].c[c], color.p[i].c[3]) : color.p[i].c[3];
        return 1;
    }
    if (R->texFn == RV_TF_SPL || R->texFn == RV_TF_S1A) {
        rv_run_mask(R, 0, in0, a, n, before, m);
        RV_EACH(i, c) s->p[i].c[c] = vmulq_f16(color.p[i].c[c], R->texFn == RV_TF_SPL ? m[i] : vsubq_f16(one, m[i]));
        return 1;
    }
    if (R->qcOp == RV_OP_PNC || R->qcOp == RV_OP_M1A || R->qcOp == RV_OP_MUA) {
        /* the mask first: often there is nothing left behind it */
        rv_run_mask(R, 1, in1, b, n, before, m);
        float16x8_t most = vdupq_n_f16(0);
        for (int i = 0; i < count; ++i) {
            if (R->qcOp != RV_OP_MUA) m[i] = vsubq_f16(one, m[i]);
            most = vmaxq_f16(most, m[i]);
        }
        if (vmaxvq_f16(most) <= 0 && R->blendOn && rv_source_over(R) && R->blendFn == RV_BF_NONE && !R->plusD) return 0;
        if (R->qcOp == RV_OP_PNC) {
            float16x8_t k[RV_RUN / 8];
            rv_run_mask(R, 0, in0, a, n, before, k);
            RV_EACH(i, c) s->p[i].c[c] = vmulq_f16(color.p[i].c[c], vmulq_f16(k[i], m[i]));
            return 1;
        }
        rv_run_input(R, 0, in0, a, n, before, s);
        RV_EACH(i, c) s->p[i].c[c] = vmulq_f16(s->p[i].c[c], white ? m[i] : vmulq_f16(m[i], color.p[i].c[c]));
        return 1;
    }
    rv_run_input(R, 0, in0, a, n, before, s);
    if (R->qcOp == RV_OP_LRP || R->qcOp == RV_OP_ADD || R->qcOp == RV_OP_BDS || R->qcOp == RV_OP_BVC) {
        RvRun t;
        rv_run_input(R, 1, in1, b, n, before, &t);
        for (int i = 0; i < count; ++i) {
            const float16x8_t much = R->qcOp == RV_OP_LRP ? color.p[i].c[3] : s->p[i].c[3];
            m[i] = vmulq_f16(much, color.p[i].c[3]); /* for the matrix */
            for (int c = 0; c < 4; ++c) {
                const float16x8_t x = s->p[i].c[c], y = t.p[i].c[c];
                if (R->qcOp == RV_OP_ADD)
                    s->p[i].c[c] = vminq_f16(vaddq_f16(x, y), one);
                else if (R->qcOp == RV_OP_LRP)
                    s->p[i].c[c] = vfmaq_f16(y, vsubq_f16(x, y), much);
                else if (R->qcOp == RV_OP_BDS)
                    s->p[i].c[c] = vfmaq_f16(y, vsubq_f16(before->p[i].c[c], y), much);
                else
                    s->p[i].c[c] = R->vcmValid ? y : vmulq_n_f16(y, (__fp16)(51.0f / 256.0f));
            }
        }
        if (R->qcOp == RV_OP_BVC && R->vcmValid) rv_run_matrix(R->vcm, R->vcmP0, R->vcmP1, s, m, count);
        return 1;
    }
    if (R->qcOp == RV_OP_VCM) {
        if (!R->vcmValid) {
            RV_EACH(i, c) s->p[i].c[c] = vmulq_n_f16(s->p[i].c[c], (__fp16)(51.0f / 256.0f));
            return 1;
        }
        for (int i = 0; i < count; ++i)
            m[i] = vmulq_f16(s->p[i].c[3], color.p[i].c[3]);
        RV_EACH(i, c) s->p[i].c[c] = rv_sat8(before->p[i].c[c]);
        rv_run_matrix(R->vcm, R->vcmP0, R->vcmP1, s, m, count);
        return 1;
    }
    if (R->texFn == RV_TF_MIX) {
        RvRun t;
        if (in1 != RV_IN_NONE)
            rv_run_input(R, 1, in1, b, n, before, &t);
        RV_EACH(i, c) {
            const float16x8_t x = s->p[i].c[c], y = in1 != RV_IN_NONE ? t.p[i].c[c] : vdupq_n_f16(0);
            s->p[i].c[c] = vfmaq_n_f16(x, vsubq_f16(y, x), (__fp16)rv_satf(R->tfArg[c]));
        }
        return 1;
    }
    if (R->texFn) {
        for (int i = 0; i < count; ++i) {
            const float16x8_t k = color.p[i].c[3];
            const rv_px4 x = rv_function4(R, rv_px_part(&s->p[i], 0), vcvt_f32_f16(vget_low_f16(k)));
            const rv_px4 y = rv_function4(R, rv_px_part(&s->p[i], 1), vcvt_high_f32_f16(k));
            s->p[i] = rv_px_whole(&x, &y);
        }
        return 1;
    }
    if (!white) RV_EACH(i, c) s->p[i].c[c] = vmulq_f16(s->p[i].c[c], color.p[i].c[c]);
#undef RV_EACH
    return 1;
}

/* n pixels of a row that begins at `to` */
static void rv_run_row(const RvRaster *R, uint8_t *to, int n, const RvRunRow *whole) {
    const int half = R->dstPf == 115u;
    const size_t size = half ? 8u : 4u;
    const size_t texel[2] = {R->t0.pf == 115u ? 8u : 4u, R->t1.pf == 115u ? 8u : 4u};
    const int reads = R->blendOn || R->wmask != 15u || R->plusD || R->needDst;
    RvRunRow w = *whole;
    for (int from = 0; from < n; from += RV_RUN, to += RV_RUN * size) {
        const int m = n - from < RV_RUN ? n - from : RV_RUN, count = (m + 7) / 8, rest = m & 7;
        for (int k = 0; k < 2; ++k) {
            const RvStage *s = &whole->at[k];
            w.at[k].u = s->u + s->du * (float)from, w.at[k].v = s->v + s->dv * (float)from;
            if (s->from) w.at[k].from = s->from + (size_t)from * texel[k];
        }
        for (int c = 0; c < 4; ++c)
            w.color[c] = whole->color[c] + whole->change[c] * (float)from;
        uint8_t last[64] = {0}; /* the pixels of the last vector: those behind the row belong to others */
        RvRun d, s;
        if (rest) memcpy(last, to + (size_t)(m - rest) * size, (size_t)rest * size);
        if (reads)
            for (int i = 0; i < count; ++i)
                d.p[i] = rv_px_load(rest && i == count - 1 ? last : to + (size_t)i * 8u * size, half);
        if (!rv_run_source(R, &w, m, &d, &s)) continue;
        if (R->blendFn == RV_BF_VCM) { /* rv_vcm_sover */
            if (!R->bvcmValid) continue;
            float16x8_t a[RV_RUN / 8];
            for (int i = 0; i < count; ++i) {
                a[i] = s.p[i].c[3];
                for (int c = 0; c < 4; ++c)
                    s.p[i].c[c] = rv_sat8(d.p[i].c[c]);
            }
            rv_run_matrix(R->bvcm, R->bvcmP0, R->bvcmP1, &s, a, count);
        }
        for (int i = 0; i < count; ++i) {
            rv_px o;
            if (R->blendFn == RV_BF_VCM) {
                const float16x8_t keep = vsubq_f16(vdupq_n_f16(1), s.p[i].c[3]);
                for (int c = 0; c < 4; ++c)
                    o.c[c] = vfmaq_f16(s.p[i].c[c], d.p[i].c[c], keep);
            } else {
                o = rv_run_blend(R, &s.p[i], &d.p[i]);
            }
            for (int c = 0; c < 4; ++c)
                if (!(R->wmask & (8u >> c))) o.c[c] = d.p[i].c[c];
            rv_px_store(rest && i == count - 1 ? last : to + (size_t)i * 8u * size, half, &o);
        }
        if (rest) memcpy(to + (size_t)(m - rest) * size, last, (size_t)rest * size);
    }
}
