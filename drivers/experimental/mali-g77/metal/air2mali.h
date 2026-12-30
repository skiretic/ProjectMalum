/* SPDX-License-Identifier: MIT */
/* Apple AIR -> NIR -> Mali Valhall v9 (Mali-G77).
 * AIR -> NIR is the fork's drivers/v3d71/air2v3d/runtime/air2nir.c (MIT), the code
 * generator is Valkyrie's src/panfrost/compiler (MIT). */
#ifndef AIR2MALI_H
#define AIR2MALI_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

struct nir_shader;
struct pan_varying_layout;

/* Resource tables of the plug-in on v9. A shader names a resource by (table, index). */
enum a2m_table {
    A2M_TABLE_BUFFER = 0,  /* [[buffer(n)]] read as constant data, slot 31 = driver parameters */
    A2M_TABLE_ATTR = 1,    /* vertex attributes ([[stage_in]]) */
    A2M_TABLE_SAMPLER = 2, /* [[sampler(n)]], inline samplers from 16 on */
    A2M_TABLE_TEXTURE = 3, /* [[texture(n)]] */
    A2M_TABLE_IMAGE = 4,   /* textures that are written */
    A2M_TABLE_STORAGE = 5, /* [[buffer(n)]] that are written */
    A2M_TABLE_COUNT = 6,
    A2M_TABLE_SLOTS = 8 /* the hardware takes them in fours */
};

/* What the driver puts at the start of a program's FAU, 32-bit words. A program that reads none of it
 * reserves none (a2m_program.sysval_words). */
enum a2m_sysval {
    A2M_SYS_VIEWPORT_SCALE = 0,  /* float[3], vertex */
    A2M_SYS_VIEWPORT_OFFSET = 3, /* float[3], vertex */
    A2M_SYS_FIRST_VERTEX = 6,
    A2M_SYS_BASE_INSTANCE = 7,
    A2M_SYS_NOPERSPECTIVE = 8,  /* mask, vertex */
    A2M_SYS_RT_CONVERSION = 0,  /* uint[8], fragment: internal conversion of each target, for LD_TILE */
    A2M_SYS_BLEND_CONSTANT = 8, /* float[4], fragment that blends */
    A2M_SYS_GROUPS = 0,         /* uint[3], kernel: threadgroups of the dispatch */
    A2M_SYS_BASE_GROUP = 3,     /* uint[3], kernel */
    A2M_SYS_GROUP_SIZE = 6,     /* uint[3], kernel whose threadgroup size comes with the dispatch */
};

enum a2m_late { /* why a fragment shader's depth and stencil test must wait for it */
                A2M_WRITES_DEPTH = 1,
                A2M_WRITES_STENCIL = 2,
                A2M_WRITES_MEMORY = 4,
                A2M_PER_SAMPLE = 8, /* no reason to wait: it runs once for each sample */
};

#define A2M_BUFFERS 96 /* the most that a stage names */
struct a2m_buffers {
    uint32_t mask[A2M_BUFFERS / 32];
};

struct a2m_program {
    uint8_t *code;
    uint32_t size;
    int stage; /* mesa_shader_stage */
    uint32_t work_regs, tls_size, wls_size;
    uint64_t preload;      /* register mask, SPD.preload takes bits 48..63 */
    uint32_t sysval_words; /* enum a2m_sysval, at the start of the FAU; even */
    uint32_t fau_words;    /* all of it: the driver's words, then the compiler's constants */
    uint32_t fau[128]; /* a constant, or for the words of 'fau_from_buffer' (buffer << 16 | byte offset) */
    uint32_t fau_from_buffer[4]; /* bit per word: the driver copies it from a bound buffer for each draw */
    bool reads_tile;             /* framebuffer fetch: LD_TILE, no copy of the target */
    bool can_discard;
    bool needs_helpers;        /* derivatives or barriers */
    uint8_t late;              /* enum a2m_late; in what was padding: the shader files on disk stay valid */
    uint32_t triangles_offset; /* vertex: entry for anything but points (no point size written) */
    uint32_t secondary_offset, secondary_regs; /* vertex: the varying shader of IDVS (0: none) */
    uint64_t secondary_preload;
    uint32_t instrs;
    float cycles;   /* per thread, the busiest unit, from the compiler's model */
    char bound[24]; /* which unit that is */
    uint32_t spills, fills;
};

/* 'nir' as it leaves air2nir; consumed. 'varyings': written for a vertex shader, read for a
 * fragment shader linked to it (NULL: unlinked, through attribute descriptors).
 * 'push_buffers': buffers whose contents are known when the draw is encoded (setBytes, or never written by
 * the GPU); their constants go through the FAU, which costs no load. */
bool a2m_compile(struct nir_shader *nir, struct pan_varying_layout *varyings, uint32_t push_buffers,
                 struct a2m_program *out, char *err, size_t err_size);
struct a2m_options {
    struct a2m_buffers push_buffers;
    uint32_t raw_targets; /* mask: framebuffer fetch reads these as integers */
    bool samples4;        /* for passes with 4 samples per pixel */
    bool preload;         /* runs before a tile's primitives: no ATEST */
    const void *blend;    /* nir_lower_blend_options: blending the hardware lacks, in the shader */
    /* called with the shader the code generator gets, for the software GPU of the tests */
    void (*final_nir)(void *ctx, struct nir_shader *nir);
    void *ctx;
};
bool a2m_compile_ex(struct nir_shader *nir, struct pan_varying_layout *varyings, const struct a2m_options *o,
                    struct a2m_program *out, char *err, size_t err_size);
void a2m_program_finish(struct a2m_program *p);
void a2m_disassemble(const struct a2m_program *p, FILE *f);

#ifdef __cplusplus
}
#endif
#endif
