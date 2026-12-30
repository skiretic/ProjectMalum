/* SPDX-License-Identifier: MIT */
/* Mali v9 (Mali-G77) behind the renderer's mfv3d.h: what the shader and job halves share.
 * What the hardware wants to know of a shader, a format and a blend: Mesa's src/panfrost (MIT). */
#ifndef MFV9_PRIVATE_H
#define MFV9_PRIVATE_H
#include "mfv3d.h"

#include "air2mali.h"
#include "g77_desc.h"

struct nir_shader;

/* Behind mf_shader.prog_data. The BO holds the code, then the shader program descriptors. */
struct mfv9_program {
    struct a2m_program p;
    uint32_t program_va, varying_program_va; /* descriptors; the second: 0 = no varyings */
    uint32_t varying_bytes;                  /* vertex: per vertex */
    bool points_wanted;
    bool points;                             /* vertex: for points, whose size it writes */
    /* fragment */
    enum mf_format formats[MF_MAX_RTS];
    uint32_t targets;
    bool samples4, alpha_to_coverage;
    struct nir_shader *source;           /* for the variants: blending in the shader, constants */
    struct pan_varying_layout *varyings; /* of the vertex shader it is linked to; a vertex shader: its own, with 'source' */
    struct a2m_buffers constants;        /* it reads them at fixed places */
    uint32_t draws;                      /* that could have used a variant with constants, before there was one */
    struct mfv9_variant {
        struct mfv9_variant *next;
        uint32_t key[MF_MAX_RTS];
        struct a2m_buffers constants;
        struct mf_shader sh;
    } *variants;
};
static inline struct mfv9_program *mfv9_program(const struct mf_shader *sh) {
    return (struct mfv9_program *)sh->prog_data;
}

enum {
    MFV9_CORES = 23,          /* of the G77 MC9: the highest core number + 1 (shader-present 0x660067) */
    MFV9_CORE_THREADS = 1024, /* that one core runs at once */
    MFV9_MAX_STACK = 4096,    /* per thread */
    MFV9_DRAWS_BEFORE_VARIANT = 64,
};
/* The memory for threads of 'bytes' each, named in the storage descriptor. Kernels and fragment work of a device never
 * run at the same time (g77_service.cpp), so they share one. NULL: no memory. */
struct mf_bo *mfv9_stack(struct mf_device *dev, uint32_t bytes, uint32_t *storage);
bool mfv9_grown(struct mf_device *dev, struct mf_bo **bo, uint32_t bytes, const char *name, bool map);

/* a color as the tile buffer's clear value, for the formats that are kept as in memory */
void mfv9_clear_bits(enum mf_format f, const double c[4], uint32_t w[4]);

int mfv9_job_find(const struct mf_job *job, const struct mf_bo *bo); /* -1: not in its list */

struct mfv9_format {
    bool ok, raw; /* raw: the shader reads and writes integers, no blending */
    bool srgb;
    bool no_target; /* textures only */
    bool
        bits; /* the tile buffer holds the bits of memory: the hardware cannot blend them, nor average samples */
    bool astc8; /* textures only: 16 bytes for 8x8 pixels */
    bool
        no_average; /* floats: the hardware blends them, but averages their bits, not their values (Mesa, MIT, for half floats: not before v11) */
    uint32_t internal, writeback, swizzle, tile_bytes;
    uint32_t tile_format; /* conversion for blending and LD_TILE */
    uint32_t texture;     /* pixel format of a texture on the same memory */
    uint32_t clump;       /* its plane's */
    uint32_t cpp;         /* bytes of a pixel, or of a block of side x side pixels */
    uint32_t side;
};
struct mfv9_format mfv9_format(enum mf_format f);
/* of a vertex attribute (enum mf_attr_type) */
uint32_t mfv9_attribute_format(uint8_t type, unsigned components);
uint32_t mfv9_float_format(unsigned components); /* of a vertex attribute */

bool mfv9_heap_full(const struct mf_job *job,
                    const struct mf_draw *d); /* the draw belongs into another job */
/* up to MF_MAX_RTS targets */
static inline uint32_t mfv9_targets(const struct mf_job *job) {
    return job->general ? job->nrt : job->has_color1 ? 2 : 1;
}
static inline const struct mf_surface *mfv9_target(const struct mf_job *job, uint32_t i) {
    return job->general ? &job->rt[i].surf : i ? &job->color1 : &job->color;
}

/* the program that loads a tile's old contents, for this mix of targets (raw: mask, those kept as bits) */
const struct mf_shader *mfv9_preload_shader(struct mf_device *dev, uint32_t targets, uint32_t raw,
                                            bool samples4);
const struct mf_shader *mfv9_average_shader(struct mf_device *dev, uint32_t targets); /* a bit for each */
const struct mf_shader *mfv9_preload_depth_shader(struct mf_device *dev, bool depth, bool stencil,
                                                  bool samples4, bool depth16);
/* 'eq': per target rgb func | src << 4 | dst << 12, alpha the same << 32, mask << 60; blending the hardware
 * lacks. NULL: out of memory */
struct mfv9_blend {
    uint8_t func[2], src[2], dst[2]; /* rgb, alpha; V3D_BLEND_* numbers as in struct mf_draw */
    uint8_t mask;
    bool enable;
    uint8_t logic_op; /* MTLLogicOperation + 1, instead of blending. 0: none */
};
const struct mf_shader *mfv9_variant(struct mf_device *dev, const struct mf_shader *fs, uint32_t which,
                                           const struct mfv9_blend *all,
                                     const struct a2m_buffers *fixed);
/* the equation word, false: not in hardware */
bool mfv9_blend_equation(const struct mfv9_blend *b, bool is_float, uint32_t *equation, bool *reads,
                         bool *opaque);

/* For the software GPU of tests/g77, which cannot run machine code: a program's BO also holds its final NIR, serialized,
 * and this 64 bytes behind its first descriptor. */
enum { MFV9_NIR_MAGIC = 0x4E495239 };
struct mfv9_nir {
    uint32_t magic, bytes; /* the NIR begins 64 bytes behind this */
    uint64_t hash;
};
extern bool mfv9_keep_nir; /* set by mf_device_init() when the kernel says that the GPU is that one */
/* Diagnostic builds: words in MALUM_EDGE change how this process draws, one difference to Mesa each (tests/g77/edges.m). */
#if MALUM_GRAPHICS_DIAGNOSTICS
#include <stdlib.h>
#include "../switch_file.h"
static inline bool mfv9_edge(const char *word) {
    const char *text = getenv("MALUM_EDGE");
    return text && malum_switch_word(text, word);
}
#else
static inline bool mfv9_edge(const char *word) {
    return (void)word, false;
}
#endif
#endif
