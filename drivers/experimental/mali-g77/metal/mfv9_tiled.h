// SPDX-License-Identifier: MIT
/* Copies of sampled textures, with their pixels in tiles instead of rows. Who makes them, and when: mfcs/tiled_textures.inc. */
#ifndef MFV9_TILED_H
#define MFV9_TILED_H
#include "mfv3d.h"

/* What a copy of a texture of 'format' would be (MF_TILING_*), for its first level's size; MF_TILING_RASTER: there is none.
 * 'compressed': AFBC where the hardware has it for the format, else tiles. */
enum mf_tiling mfv9_tiled_kind(enum mf_format format, uint32_t width, uint32_t height, bool compressed);

/* Fills in a surface that has format, width, height, levels, cube and tiling, but no memory yet. Returns the bytes it needs,
 * 128-byte aligned; 0: too many. */
uint32_t mfv9_tiled_layout(struct mf_surface *s);

/* Its planes, 8 words for each level of each face, face after face: mf_surface.planes. */
void mfv9_tiled_planes(const struct mf_surface *s, uint32_t *planes);

/* The job that fills 'to' from 'from', which has its rows as mf_job_draw() wants them, and as many levels and faces. It takes
 * mfv9_tiled_job_bytes() of zeroed memory at 'at' in 'mem', 256-byte aligned. False: out of memory. */
uint32_t mfv9_tiled_job_bytes(const struct mf_surface *to);
bool mfv9_tiled_job(struct mf_device *dev, const struct mf_surface *from, const struct mf_surface *to,
                    struct mf_bo *mem, uint32_t at, struct mf_submit_cl *out);
#endif
