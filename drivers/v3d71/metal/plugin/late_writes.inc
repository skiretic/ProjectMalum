/* "latecheck" in malum_on (diagnostic builds): does WindowServer change a buffer after the draw that reads it?
 * Part of MalumV3DMetal.m, which is compiled as a whole.
 * Metal reads a buffer once its command buffer is committed. The compositor here reads vertices, indices and matrices
 * while the draw is encoded, and copies the buffers of its other passes when the pass ends. Bytes that come later would
 * be missing, and their triangles with them. So what was read is kept, and compared when the command buffer is committed. */
#if MALUM_GRAPHICS_DIAGNOSTICS
enum { RV_LATE_MOST = 8192, RV_LATE_BYTES = 16 << 20 };
static struct rv_late {
    const void *cb;
    MalumV3DBuffer *b; /* retained, so that its memory stays */
    const uint8_t *p;
    const char *what;
    size_t len, copy;
} *gLate;
static uint8_t *gLateCopy;
static size_t gLateUsed;
static unsigned gLateN, gLateFull, gLateTold;
static uint64_t gLateRanges, gLateBytes, gLateChanged, gLateSaid;
static rv_lock_t gLateLock;
static int gLateSpoil;
static unsigned gLateNotes;

static int rv_late_on(void) {
    static int env = -1;
    if (env < 0)
        env = getenv("MALUM_LATECHECK") ? getenv("MALUM_LATECHECK")[0] - 48
                                        : 0; /* 2: each 100th copy is made wrong, to try the check */
    gLateSpoil = env == 2;
    return gIsWindowServer && (env || rv_on_word("latecheck"));
}
/* what was read: len bytes at p, which are in b */
static void rv_late_note(const void *cb, MalumV3DBuffer *b, const uint8_t *p, size_t len, const char *what) {
    if (!cb || !b || !p || !len || !rv_late_on()) return;
    const uint8_t *lo = (const uint8_t *)b->_contents, *hi = lo + b->_length;
    if (!lo || p < lo || p >= hi) return;
    if (len > (size_t)(hi - p)) len = (size_t)(hi - p);
    os_unfair_lock_lock(&gLateLock);
    if (!gLate) gLate = calloc(RV_LATE_MOST, sizeof(*gLate));
    if (!gLateCopy) gLateCopy = malloc(RV_LATE_BYTES);
    if (!gLate || !gLateCopy || gLateN == RV_LATE_MOST || len > RV_LATE_BYTES - gLateUsed) {
        ++gLateFull;
    } else {
        gLate[gLateN++] = (struct rv_late){cb, [b retain], p, what, len, gLateUsed};
        memcpy(gLateCopy + gLateUsed, p, len);
        if (gLateSpoil && ++gLateNotes % 100 == 0) gLateCopy[gLateUsed + len / 2] ^= 1;
        gLateUsed += len;
    }
    os_unfair_lock_unlock(&gLateLock);
}
/* a vertex binding: only if it is a buffer, not bytes that were copied when they were set */
static void rv_late_note_binding(MalumV3DRenderCommandEncoder *e, NSUInteger idx, const uint8_t *p,
                                 size_t len, const char *what) {
    if (idx < 16 && !(idx < 8 && e->_vertexData[idx].length))
        rv_late_note(e->_cb, e->_vbufs[idx], p, len, what);
}
static void rv_late_check(const void *cb) {
    if (!gLateN && !rv_late_on()) return;
    os_unfair_lock_lock(&gLateLock);
    unsigned kept = 0;
    for (unsigned i = 0; i < gLateN; ++i) {
        struct rv_late *r = &gLate[i];
        if (r->cb != cb) {
            gLate[kept++] = *r;
            continue;
        }
        const uint8_t *was = gLateCopy + r->copy;
        size_t first = 0, last = r->len;
        ++gLateRanges;
        gLateBytes += r->len;
        if (memcmp(was, r->p, r->len)) {
            while (first < r->len && was[first] == r->p[first])
                ++first;
            while (last > first && was[last - 1] == r->p[last - 1])
                --last;
            ++gLateChanged;
            if (last > first && gLateTold < 200) {
                ++gLateTold;
                uint32_t a = 0, z = 0;
                const size_t at = first & ~(size_t)3, n = r->len - at < 4 ? r->len - at : 4;
                memcpy(&a, was + at, n);
                memcpy(&z, r->p + at, n);
                char m[240];
                snprintf(m, sizeof(m),
                         "WRITTEN AFTER THE DRAW: %s, read %u of command buffer %p, %lu bytes, changed from "
                         "%lu to %lu, first %08x, now %08x",
                         r->what, i, cb, (unsigned long)r->len, (unsigned long)first, (unsigned long)last, a,
                         z);
                malum_public_log(m);
            }
        }
        [r->b release];
    }
    gLateN = kept;
    if (!kept) gLateUsed = 0; /* else the copies stay where they are until all are compared */
    const uint64_t now = rv_uptime_ns();
    char m[200] = "";
    if (now - gLateSaid > 10000000000ull) {
        gLateSaid = now;
        snprintf(m, sizeof(m),
                 "LATECHECK so far: %llu reads, %llu KiB, %llu changed before the commit, %u not looked at; "
                 "%u draws left out",
                 (unsigned long long)gLateRanges, (unsigned long long)(gLateBytes >> 10),
                 (unsigned long long)gLateChanged, gLateFull, gRvStatSkips);
    }
    os_unfair_lock_unlock(&gLateLock);
    if (m[0]) malum_public_log(m);
}
#else
#define rv_late_note(cb, b, p, len, what) ((void)0)
#define rv_late_note_binding(e, idx, p, len, what) ((void)0)
#define rv_late_check(cb) ((void)0)
#endif
