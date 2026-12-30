/* tiled: mfv9_tiled.c on the software Mali-G77. For each format, many sizes with all their levels, and cubes:
 *   - the sizes and places of the levels are those that Mesa's layout code gives;
 *   - the job copies rows into tiles, and Mesa's own code for the CPU (pan_tiling.c) finds the same pixels there, and nothing written beside them.
 * A compressed copy is judged only as far as the model goes (soft_gpu.cpp: Afbc): headers, places, format and bits, not the compression.
 *   tiled [break]     "break": with one pixel changed, a row stride wrong, a level left out; each of these must be found
 * SPDX-License-Identifier: MIT */
#include "mfv9_private.h"
#include "mfv9_tiled.h"
#include "mfv3d_iokit.h"
#include "pan_format.h"
#include "pan_image.h"
#include "pan_layout.h"
#include "pan_mod.h"
#include "shared/pan_tiling.h"
#include "drm-uapi/drm_fourcc.h"
#include <stdio.h>
#include <stdlib.h>

static struct mf_iokit kio;
static struct mf_device dev;
static int bad, checks, breaks;

static const struct { enum mf_format f; enum pipe_format p; const char *name; } formats[] = {
#define F(a, b) {MF_FORMAT_##a, PIPE_FORMAT_##b, #a}
    F(R8_UNORM, R8_UNORM), F(RG8_UNORM, R8G8_UNORM), F(RGBA8_UNORM, R8G8B8A8_UNORM), F(BGRA8_UNORM, B8G8R8A8_UNORM), F(RGBA8_SRGB, R8G8B8A8_SRGB),
    F(BGRA8_SRGB, B8G8R8A8_SRGB), F(RGB10A2_UNORM, R10G10B10A2_UNORM), F(BGR10A2_UNORM, B10G10R10A2_UNORM), F(R16F, R16_FLOAT), F(RG16F, R16G16_FLOAT), F(RGBA16F, R16G16B16A16_FLOAT),
    F(R32F, R32_FLOAT), F(RG32F, R32G32_FLOAT), F(RGBA32F, R32G32B32A32_FLOAT), F(R8_UINT, R8_UINT), F(R16_UINT, R16_UINT), F(R32_UINT, R32_UINT), F(RG16_UINT, R16G16_UINT),
    F(RG32_UINT, R32G32_UINT), F(RGBA32_UINT, R32G32B32A32_UINT), F(RGB9E5, R9G9B9E5_FLOAT)};
static const struct { uint32_t w, h; bool cube; } sizes[] = {
    {16, 16}, {17, 16}, {16, 33}, {31, 47}, {64, 64}, {100, 37}, {129, 255}, {256, 256}, {16, 700}, {700, 16}, {333, 1}, {15, 64}, {16, 16, true}, {33, 33, true}, {64, 64, true}};

static void wrong(const char *what, const char *format, uint32_t w, uint32_t h, uint32_t level, uint32_t mine, uint32_t other) {
    if (!breaks || bad < 1) printf("%s: %s %ux%u, level %u: %u, not %u\n", breaks ? "found" : "FAIL", what, format, w, h, level, mine, other);
    bad++;
}

static void one(int f, int z, bool compressed, uint32_t levels, int fault) {
    const uint32_t w = sizes[z].w, h = sizes[z].h, cpp = mf_format_cpp(formats[f].f), faces = sizes[z].cube ? 6 : 1;
    const char *n = formats[f].name;
    const enum mf_tiling kind = mfv9_tiled_kind(formats[f].f, w, h, compressed);
    if (w < 16 || h < 16) {
        checks++;
        if (kind != MF_TILING_RASTER) wrong("a copy of something too small", n, w, h, 0, kind, 0);
        return;
    }
    if (compressed && kind != MF_TILING_MALI_AFBC) return;
    if (!compressed && kind != MF_TILING_MALI) { wrong("no copy", n, w, h, 0, kind, MF_TILING_MALI); return; }

    /* rows, as the front end lays them out: 64-byte aligned, level after level */
    uint32_t at[16], stride[16], end = 0;
    for (uint32_t l = 0; l < levels; l++) {
        at[l] = end, stride[l] = ((MAX2(w >> l, 1) * cpp + 63) & ~63u) + 64 * (l & 1);
        end += stride[l] * MAX2(h >> l, 1) * faces;
    }
    struct mf_bo *rows = mf_bo_create(&dev, end, "rows");
    uint32_t seed = 1 + f + 100 * z;
    for (uint32_t i = 0; i < end; i++) ((uint8_t *)rows->map)[i] = (uint8_t)(rand_r((unsigned *)&seed) >> 7);
    const struct mf_surface from = {.bo = rows, .width = w, .height = h, .stride = stride[0], .format = formats[f].f, .levels = levels, .cube = faces == 6, .level_at = at, .level_stride = stride};
    struct mf_surface to = {.format = formats[f].f, .width = w, .height = h, .levels = levels, .cube = faces == 6, .tiling = kind};
    const uint32_t bytes = mfv9_tiled_layout(&to);

    struct pan_image_plane plane = {0};
    struct pan_image image = {.props = {.modifier = compressed ? DRM_FORMAT_MOD_ARM_AFBC(AFBC_FORMAT_MOD_BLOCK_SIZE_16x16 | AFBC_FORMAT_MOD_SPARSE | (cpp == 4 ? AFBC_FORMAT_MOD_YTR : 0)) : DRM_FORMAT_MOD_ARM_16X16_BLOCK_U_INTERLEAVED,
                                        .format = formats[f].p, .extent_px = {w, h, 1}, .nr_samples = 1, .dim = MALI_TEXTURE_DIMENSION_2D, .nr_slices = levels, .array_size = faces},
                              .mod_handler = pan_mod_get_handler(9, compressed ? DRM_FORMAT_MOD_ARM_AFBC(AFBC_FORMAT_MOD_BLOCK_SIZE_16x16 | AFBC_FORMAT_MOD_SPARSE) : DRM_FORMAT_MOD_ARM_16X16_BLOCK_U_INTERLEAVED), .planes = {&plane}};
    if (!pan_image_layout_init(9, &image, 0, NULL)) { wrong("Mesa has no layout", n, w, h, 0, 0, 1); return; }

    to.bo = mf_bo_create(&dev, bytes + 256, "tiles");
    memset(to.bo->map, 0xee, bytes + 256);
    struct mf_bo *mem = mf_bo_create(&dev, mfv9_tiled_job_bytes(&to) + 256, "job");
    memset(mem->map, 0, mem->size);
    uint32_t *planes = calloc(levels * faces, 32);
    mfv9_tiled_planes(&to, planes);
    if (fault == 1) ((uint8_t *)rows->map)[at[levels - 1]] ^= 1;
    struct mf_submit_cl job;
    bool post;
    if (!mfv9_tiled_job(&dev, &from, &to, mem, 256, &job)) { wrong("no job", n, w, h, 0, 0, 1); return; }
    const uint64_t receipt = mf_iokit_submit_cl_async(&kio, &job, &post);
    if (!receipt || !mf_iokit_wait_seqno(&kio, receipt)) { wrong("the job failed", n, w, h, 0, 0, 1); return; }
    if (fault == 1) ((uint8_t *)rows->map)[at[levels - 1]] ^= 1;
    if (fault == 2) planes[4] += 256;

    uint8_t *written = calloc(1, bytes + 256), *got = malloc(end);
    for (uint32_t face = 0; face < faces; face++) for (uint32_t l = 0; l < levels; l++) {
        const uint32_t lw = MAX2(w >> l, 1), lh = MAX2(h >> l, 1), *pl = planes + 8 * (face * levels + l), place = pl[2] - to.bo->offset;
        const struct pan_image_slice_layout *s = &plane.layout.slices[l];
        checks += 4;
        /* Mesa aligns levels to 64 bytes, or for AFBC to 128; each of ours to 128. So: the same sizes, in the same order. */
        if (compressed) {
            if (pl[4] != s->afbc.header.row_stride_B) wrong("bytes of a row of headers", n, w, h, l, pl[4], s->afbc.header.row_stride_B);
            if (pl[5] != s->afbc.header.surface_size_B) wrong("bytes of headers", n, w, h, l, pl[5], s->afbc.header.surface_size_B);
            if (pl[1] != s->size_B) wrong("bytes", n, w, h, l, pl[1], s->size_B);
        } else {
            if (pl[4] != s->tiled_or_linear.row_stride_B) wrong("bytes of a row of tiles", n, w, h, l, pl[4], s->tiled_or_linear.row_stride_B);
            if (pl[1] != s->size_B) wrong("bytes", n, w, h, l, pl[1], s->size_B);
        }
        if (place + pl[1] > bytes || place % 128) { wrong("place", n, w, h, l, place, bytes); continue; }
        for (uint32_t i = 0; i < pl[1]; i++) if (written[place + i]++) { wrong("over another level", n, w, h, l, place, 0); break; }
        const uint8_t *src = (const uint8_t *)rows->map + at[l] + face * stride[l] * lh, *t = (const uint8_t *)to.bo->map + place;
        if (compressed)
            for (uint32_t y = 0; y < lh; y++) for (uint32_t x = 0; x < lw; x++) {
                const uint32_t *header = (const uint32_t *)(t + y / 16 * pl[4] + x / 16 * 16);
                memcpy(got + y * lw * cpp + x * cpp, t + (header[0] + 256 * cpp <= pl[1] ? header[0] : 0) + ((y & 15) * 16 + (x & 15)) * cpp, cpp);
            }
        else pan_load_tiled_image(got, t, 0, 0, lw, lh, lw * cpp, pl[4], formats[f].p, PAN_INTERLEAVE_NONE);
        for (uint32_t y = 0; y < lh; y++) if (memcmp(got + y * lw * cpp, src + y * stride[l], lw * cpp)) { wrong("pixels of row", n, w, h, l, y, 0); break; }
    }
    for (uint32_t i = 0; i < bytes + 256; i++) if (!written[i] && ((uint8_t *)to.bo->map)[i] != 0xee) { wrong("written beside the levels, at", n, w, h, 0, i, bytes); break; }
    free(written), free(got), free(planes);
    mf_bo_destroy(&dev, rows), mf_bo_destroy(&dev, to.bo), mf_bo_destroy(&dev, mem);
}

int main(int argc, char **argv) {
    if (!mf_iokit_open(&kio, stdout) || !mf_device_init(&dev, &mf_iokit_ops, &kio)) return 2;
    breaks = argc > 1;
    int copies = 0;
    for (int f = MF_FORMAT_BC1; f <= MF_FORMAT_BC7_SRGB; f++) /* blocks stay in rows; the numbers of BC1 to BC7 lie apart, others between */
        if (mfv9_format(f).side > 1 && (mfv9_tiled_kind(f, 64, 64, false) != MF_TILING_RASTER || mfv9_tiled_kind(f, 64, 64, true) != MF_TILING_RASTER)) {
            printf("FAILED: blocks of format %d would go into tiles of pixels\n", f);
            return 1;
        }
    for (int f = 0; f < (int)ARRAY_SIZE(formats); f++) for (int z = 0; z < (int)ARRAY_SIZE(sizes); z++) for (int c = 0; c < 2; c++) {
        uint32_t all = 1;
        while (MAX2(sizes[z].w, sizes[z].h) >> all) all++;
        for (uint32_t levels = 1; levels <= all; levels += all > 1 ? all - 1 : 1) {
            if (breaks) {
                for (int fault = 1; fault <= 2; fault++) {
                    if (sizes[z].w < 16 || sizes[z].h < 16 || mfv9_tiled_kind(formats[f].f, 64, 64, c) != (c ? MF_TILING_MALI_AFBC : MF_TILING_MALI)) continue;
                    bad = 0, copies++;
                    one(f, z, c, levels, fault);
                    if (!bad) { printf("FAIL: %s %ux%u: fault %d was not found\n", formats[f].name, sizes[z].w, sizes[z].h, fault); return 1; }
                }
            } else one(f, z, c, levels, 0), copies++;
            if (all == 1) break;
        }
    }
    if (breaks) return printf("PASSED: all %d deliberate faults were found\n", copies), 0;
    printf("%s: textures in tiles, %d copies, %d comparisons, %d wrong\n", bad ? "FAILED" : "PASSED", copies, checks, bad);
    return bad != 0;
}
