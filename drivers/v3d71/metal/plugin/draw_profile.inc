/* Diagnostics: which kinds of draws cost the CPU rasteriser its time. Lines "prof ..." in /private/tmp/malum_composite.log.
 * Part of MalumV3DMetal.m, which is compiled as a whole. */
#if MALUM_GRAPHICS_DIAGNOSTICS
struct rv_kind {
    int fs, op, in0, in1, fn, blend, blendFn, dst, src, white, linear;
};
static struct {
    struct rv_kind kind;
    uint64_t draws, pixels, ticks;
} gRvKinds[64];
static int gRvKindCount;

static void rv_profile(const RvRaster *R, const RvVert *v, uint64_t ticks) {
    static uint64_t printed;
    const int qc = R->fs == RV_FS_QC;
    const struct rv_kind kind = {R->fs,
                                 qc ? R->qcOp : 0,
                                 qc ? R->qcIn0 : 0,
                                 qc ? R->qcIn1 : 0,
                                 R->texFn,
                                 R->blendOn ? R->sRGB << 8 | R->dRGB : 0,
                                 R->blendFn,
                                 (int)R->dstPf,
                                 R->hasT0 ? (int)R->t0.pf : 0,
                                 v && v->r == 1 && v->g == 1 && v->b == 1 && v->a == 1,
                                 R->t0.linear};
    int i = 0;
    while (i < gRvKindCount && memcmp(&gRvKinds[i].kind, &kind, sizeof(kind)))
        ++i;
    if (i == gRvKindCount) {
        if (i == 64) return;
        gRvKinds[gRvKindCount++].kind = kind;
    }
    ++gRvKinds[i].draws;
    gRvKinds[i].pixels += R->pixels;
    gRvKinds[i].ticks += ticks;
    struct MalumTimebase tb;
    mach_timebase_info(&tb);
    const uint64_t now = mach_absolute_time();
    if ((now - printed) * tb.numer / tb.denom < 20000000000ull) return; /* every 20 s */
    printed = now;
    for (int n = 0; n < 12; ++n) {
        int most = -1;
        for (int k = 0; k < gRvKindCount; ++k)
            if (gRvKinds[k].ticks && (most < 0 || gRvKinds[k].ticks > gRvKinds[most].ticks)) most = k;
        if (most < 0) break;
        const struct rv_kind *k = &gRvKinds[most].kind;
        const double ms = (double)(gRvKinds[most].ticks * tb.numer / tb.denom) / 1e6;
        RV_LOG("prof %d: %.0f ms, %llu draws, %llu kpixels, fs %d op %d in %d %d fn %d blend %x/%d to %d "
               "from %d white %d linear %d",
               n, ms, gRvKinds[most].draws, gRvKinds[most].pixels / 1000u, k->fs, k->op, k->in0, k->in1,
               k->fn, k->blend, k->blendFn, k->dst, k->src, k->white, k->linear);
        gRvKinds[most].ticks = 0;
    }
    memset(gRvKinds, 0, sizeof(gRvKinds));
    gRvKindCount = 0;
}
#else
static inline void rv_profile(const RvRaster *R, const RvVert *v, uint64_t ticks) {
    (void)R;
    (void)v;
    (void)ticks;
}
#endif
