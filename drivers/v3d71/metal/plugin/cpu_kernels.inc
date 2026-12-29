/* Compute kernels that the CPU runs, for a build without a GPU driver (MALUM_CPU_METAL).
 * Part of MalumV3DMetal.m, which is compiled as a whole.
 *
 * WindowServer makes a summed-area table (MPSImageIntegral) of what lies behind the menu bar, to choose light or dark text.
 * It aborts if there is no pipeline for that, so there is one for every kernel; those that are not here do not run, and
 * draws that use their output are skipped (rv_cs_mark). */
#ifdef MALUM_CPU_METAL

/* sum_rgba_columns, then sum_rgba_rows: every pixel becomes the sum of itself and all pixels above it, or left of it.
 * Texture 0 is the source, texture 1 the destination (RGBA32Float); buffer 0 is { int2 origin; ushort2 size }. */
static int rv_cpu_running_sum(MalumV3DTexture *src, MalumV3DTexture *dst, const uint8_t *u, NSUInteger ul,
                              int rows) {
    if (!src || !dst || !src->_contents || !dst->_contents || !u || ul < 12) return 0;
    const int32_t *origin = (const int32_t *)u;
    const uint16_t *size = (const uint16_t *)(u + 8);
    const NSUInteger w = size[0], h = size[1], pf = src->_pixelFormat;
    const NSUInteger texel = pf == 125 ? 16 : 4;
    if (origin[0] || origin[1] || dst->_pixelFormat != 125 || (pf != 125 && pf != 70 && pf != 80)) return 0;
    if (w > src->_width || h > src->_height || w > dst->_width || h > dst->_height) return 0;
    if (src->_pitch < w * texel || dst->_pitch < w * 16 || h * src->_pitch > src->_bytesLen ||
        h * dst->_pitch > dst->_bytesLen)
        return 0;
    const int red = pf == 80 ? 2 : 0;
    for (NSUInteger y = 0; y < h; ++y) {
        const uint8_t *s = (const uint8_t *)src->_contents + y * src->_pitch;
        float *d = (float *)((uint8_t *)dst->_contents + y * dst->_pitch);
        const float *before = rows || !y ? NULL : (const float *)((const uint8_t *)d - dst->_pitch);
        for (NSUInteger x = 0; x < w; ++x, d += 4) {
            float v[4];
            if (pf == 125) {
                memcpy(v, s + x * 16, 16);
            } else {
                const uint8_t *p = s + x * 4;
                v[0] = (float)p[red] / 255.0f;
                v[1] = (float)p[1] / 255.0f;
                v[2] = (float)p[2 - red] / 255.0f;
                v[3] = (float)p[3] / 255.0f;
            }
            if (rows) before = x ? d - 4 : NULL;
            for (int c = 0; c < 4; ++c)
                d[c] = v[c] + (before ? before[rows ? c : (NSInteger)(x * 4) + c] : 0.0f);
        }
    }
    return 1;
}
static int rv_cpu_kernel(const char *name, MalumV3DTexture *src, MalumV3DTexture *dst, const uint8_t *u,
                         NSUInteger ul) {
    const int rows = !strcmp(name, "sum_rgba_rows");
    if (!rows && strcmp(name, "sum_rgba_columns")) return 0;
    if (!rv_cpu_running_sum(src, dst, u, ul, rows)) return 0;
    rv_tex_mark_cpu_wrote(dst);
    return 1;
}
#endif
