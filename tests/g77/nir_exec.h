/* SPDX-License-Identifier: MIT */
/* Runs the NIR that the Valhall code generator gets, up to 16 invocations at a time: a warp of vertices or of a kernel, or the four of a
 * quad. */
#ifndef NIR_EXEC_H
#define NIR_EXEC_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
struct nir_shader;
enum { NX_LANES = 16, NX_QUAD = 4 };

/* 8x8 pixels of ASTC, as RGBA bytes */
void nx_astc8(const uint8_t block[16], bool srgb, uint8_t pixels[256]);
/* one pixel of a BC block; 'which' is the plane's clump format, sRGB values stay encoded. false: no such format */
bool nx_bc(uint32_t which, const uint8_t *block, unsigned x, unsigned y, float rgba[4]);

/* What surrounds the shader. Memory accesses return false when they fault. */
struct nx_env {
    void *ctx;
    const uint32_t *fau;
    uint32_t fau_words;
    uint32_t vertex[NX_LANES], instance[NX_LANES], outputs; /* vertex: 1 position, 4 varyings */
    uint32_t packet[NX_LANES]; /* where a vertex goes */
    uint32_t pixel_x[NX_LANES], pixel_y[NX_LANES];
    bool front;
    uint32_t sample;           /* the shader runs for this one */
    uint32_t cover[NX_LANES];  /* samples that the primitive covers, and that passed what came before */
    uint32_t raster[NX_LANES]; /* samples that it covers */
    /* kernels */
    uint32_t local[NX_LANES][3], global[NX_LANES][3], group[3], subgroup[NX_LANES];
    uint32_t shared_bytes;
    uint64_t shared;            /* address of the workgroup's memory */
    void (*barrier)(void *ctx); /* returns when all of the workgroup came here */
    void *values;               /* nx_values() bytes of its own if quads take turns; else NULL */
    bool (*load)(void *ctx, uint64_t va, void *to, uint32_t bytes);
    bool (*store)(void *ctx, uint64_t va, const void *from, uint32_t bytes);
    bool (*buffer)(void *ctx, uint32_t handle, uint64_t *va, uint64_t *bytes); /* resource table look-up */
    /* 0: fault, 1: done, 2 and 3: whole numbers without and with sign, which become floats where the shader wants these */
    int (*attribute)(void *ctx, uint32_t handle, uint32_t vertex, uint32_t instance, uint32_t out[4]);
    bool (*vertex_out)(void *ctx, bool varying, uint32_t vertex, uint32_t offset, const void *from, uint32_t bytes);
    bool (*varying)(void *ctx, uint32_t offset, unsigned lane, uint32_t components, bool flat, unsigned place, uint32_t where, void *out); /* place: PAN_SAMPLE_LOC_* */
    void (*special)(void *ctx, unsigned lane, bool w, unsigned place, uint32_t where, float *out); /* depth or 1/w */
    void (*point)(void *ctx, unsigned lane, float out[2]); /* where in a point, 0 to 1 */
    void (*point_size)(void *ctx, uint32_t vertex, uint16_t half);
    bool (*texture)(void *ctx, unsigned lane, uint32_t texture, uint32_t sampler, bool fetch, bool computed, float lod, const float *uv,
                    const int32_t *xy, uint32_t layer,
                    uint32_t out[4]);
    bool (*texture_size)(void *ctx, uint32_t texture, uint32_t size[2]);
    bool (*tile_load)(void *ctx, unsigned lane, uint32_t target, uint32_t sample, uint32_t conversion, bool integer, uint32_t out[4]);
    /* the late depth and stencil test: what is left of the coverage. NULL: passes */
    uint32_t (*atest)(void *ctx, unsigned lane, uint32_t cover, float alpha);
    /* depth and stencil from the shader, NULL: not; after atest, which then tests nothing. What is left again. */
    uint32_t (*emit)(void *ctx, unsigned lane, uint32_t cover, const float *depth, const uint32_t *stencil);
    uint64_t (*blend_descriptor)(void *ctx, uint32_t target);
    bool (*blend)(void *ctx, unsigned lane, uint32_t target, uint64_t descriptor, uint32_t cover, bool integer, const uint32_t color[4]);
    char *error; /* 256 bytes */
};
struct nx_program;
struct nx_program *nx_create(struct nir_shader *s); /* takes the shader */
struct nx_program *nx_load(const void *serialized, size_t bytes);
void nx_destroy(struct nx_program *p);
bool nx_reads_tile(const struct nx_program *p);
bool nx_discards(const struct nx_program *p);
bool nx_emits_depth(const struct nx_program *p); /* or stencil */
bool nx_has_barrier(const struct nx_program *p);
size_t nx_values(const struct nx_program *p);
const char *nx_name(const struct nx_program *p);
/* 'live': invocations with effects. In a fragment shader the rest of the quad helps with derivatives. False: a fault, or something
 * unknown (then error is set) */
bool nx_run(struct nx_program *p, struct nx_env *e, uint32_t live);
extern __thread uint64_t nx_instructions; /* run by this thread */
#ifdef __cplusplus
}
#endif
#endif
