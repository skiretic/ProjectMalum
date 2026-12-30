/* SPDX-License-Identifier: MIT */
/* Shaders of the Mali v9 back end: NIR through air2mali, one BO per program.
 *
 * The functions that build pipelines are after the V3D back end's drivers/v3d71/metal/v3d/mfv3d_shader.c,
 * by Cosmo for Pectin and cam396 for Malum (both MIT).
 * The hardware's formats, blending and what a shader's descriptor says: after Mesa's src/panfrost (MIT). */
#define PAN_ARCH 9
#include "mfv9_cache.h"
#include "mfv9_private.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "compiler/glsl_types.h"
#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"
#include "compiler/nir/nir_lower_blend.h"
#include "compiler/nir/nir_serialize.h"
#include "genxml/gen_macros.h"
#include "pan_blend.h"
#include "pan_format.h"
#include "panfrost/compiler/pan_compiler.h"
#include "panfrost/compiler/pan_nir.h"
#include "util/blob.h"
#include "util/format/u_format.h"
#include "util/ralloc.h"

bool mfv9_keep_nir;

static enum pipe_format pipe_format(enum mf_format f) {
    switch (f) {
    case MF_FORMAT_BGRA8_UNORM:
        return PIPE_FORMAT_B8G8R8A8_UNORM;
    case MF_FORMAT_RGBA8_UNORM:
        return PIPE_FORMAT_R8G8B8A8_UNORM;
    case MF_FORMAT_BGRA8_SRGB:
        return PIPE_FORMAT_B8G8R8A8_SRGB;
    case MF_FORMAT_RGBA8_SRGB:
        return PIPE_FORMAT_R8G8B8A8_SRGB;
    case MF_FORMAT_R32_UINT:
        return PIPE_FORMAT_R32_UINT;
    case MF_FORMAT_R8_UINT:
        return PIPE_FORMAT_R8_UINT;
    case MF_FORMAT_RG16_UINT:
        return PIPE_FORMAT_R16G16_UINT;
    case MF_FORMAT_R8_UNORM:
        return PIPE_FORMAT_R8_UNORM;
    case MF_FORMAT_RG8_UNORM:
        return PIPE_FORMAT_R8G8_UNORM;
    case MF_FORMAT_RGB10A2_UNORM:
        return PIPE_FORMAT_R10G10B10A2_UNORM;
    case MF_FORMAT_BGR10A2_UNORM:
        return PIPE_FORMAT_B10G10R10A2_UNORM;
    case MF_FORMAT_R16F:
        return PIPE_FORMAT_R16_FLOAT;
    case MF_FORMAT_RG16F:
        return PIPE_FORMAT_R16G16_FLOAT;
    case MF_FORMAT_RGBA16F:
        return PIPE_FORMAT_R16G16B16A16_FLOAT;
    case MF_FORMAT_R32F:
        return PIPE_FORMAT_R32_FLOAT;
    case MF_FORMAT_RG32F:
        return PIPE_FORMAT_R32G32_FLOAT;
    case MF_FORMAT_RGBA32F:
        return PIPE_FORMAT_R32G32B32A32_FLOAT;
    case MF_FORMAT_ASTC_8X8:
        return PIPE_FORMAT_ASTC_8x8;
    case MF_FORMAT_ASTC_8X8_SRGB:
        return PIPE_FORMAT_ASTC_8x8_SRGB;
    case MF_FORMAT_RGB9E5:
        return PIPE_FORMAT_R9G9B9E5_FLOAT;
    case MF_FORMAT_BC1:
        return PIPE_FORMAT_DXT1_RGBA;
    case MF_FORMAT_BC1_SRGB:
        return PIPE_FORMAT_DXT1_SRGBA;
    case MF_FORMAT_BC2:
        return PIPE_FORMAT_DXT3_RGBA;
    case MF_FORMAT_BC2_SRGB:
        return PIPE_FORMAT_DXT3_SRGBA;
    case MF_FORMAT_BC3:
        return PIPE_FORMAT_DXT5_RGBA;
    case MF_FORMAT_BC3_SRGB:
        return PIPE_FORMAT_DXT5_SRGBA;
    case MF_FORMAT_BC4:
        return PIPE_FORMAT_RGTC1_UNORM;
    case MF_FORMAT_BC4_SNORM:
        return PIPE_FORMAT_RGTC1_SNORM;
    case MF_FORMAT_BC5:
        return PIPE_FORMAT_RGTC2_UNORM;
    case MF_FORMAT_BC5_SNORM:
        return PIPE_FORMAT_RGTC2_SNORM;
    case MF_FORMAT_BC6H:
        return PIPE_FORMAT_BPTC_RGB_UFLOAT;
    case MF_FORMAT_BC6H_SIGNED:
        return PIPE_FORMAT_BPTC_RGB_FLOAT;
    case MF_FORMAT_BC7:
        return PIPE_FORMAT_BPTC_RGBA_UNORM;
    case MF_FORMAT_BC7_SRGB:
        return PIPE_FORMAT_BPTC_SRGBA;
#define X(name, type, bits, cpp, image, pipe)                                                                \
    case MF_FORMAT_##name:                                                                                   \
        return PIPE_FORMAT_##pipe;
        MF_PLAIN_TARGETS(X)
#undef X
    default:
        return PIPE_FORMAT_NONE;
    }
}

uint32_t mf_format_cpp(enum mf_format f) {
    if (f == MF_FORMAT_S8) return 1;
    if (f == MF_FORMAT_D32F) return 4;
    return util_format_get_blocksize(pipe_format(f));
}

/* The plane of a texture in BC blocks says which ones; its pixel format is that of the texels. As Mesa has it (MIT):
 * special_clump_formats in src/panfrost/lib/pan_texture.c. 0: no such format */
static uint32_t bc_clump(enum mf_format f) {
    switch (f) {
    case MF_FORMAT_BC1:
    case MF_FORMAT_BC1_SRGB:
        return MALI_CLUMP_FORMAT_BC1_UNORM;
    case MF_FORMAT_BC2:
    case MF_FORMAT_BC2_SRGB:
        return MALI_CLUMP_FORMAT_BC2_UNORM;
    case MF_FORMAT_BC3:
    case MF_FORMAT_BC3_SRGB:
        return MALI_CLUMP_FORMAT_BC3_UNORM;
    case MF_FORMAT_BC4:
        return MALI_CLUMP_FORMAT_BC4_UNORM;
    case MF_FORMAT_BC4_SNORM:
        return MALI_CLUMP_FORMAT_BC4_SNORM;
    case MF_FORMAT_BC5:
        return MALI_CLUMP_FORMAT_BC5_UNORM;
    case MF_FORMAT_BC5_SNORM:
        return MALI_CLUMP_FORMAT_BC5_SNORM;
    case MF_FORMAT_BC6H:
        return MALI_CLUMP_FORMAT_BC6H_UF16;
    case MF_FORMAT_BC6H_SIGNED:
        return MALI_CLUMP_FORMAT_BC6H_SF16;
    case MF_FORMAT_BC7:
    case MF_FORMAT_BC7_SRGB:
        return MALI_CLUMP_FORMAT_BC7_UNORM;
    default:
        return 0;
    }
}

struct mfv9_format mfv9_format(enum mf_format f) {
    const enum pipe_format p = pipe_format(f);
    struct mfv9_format out = {0};
    if (p == PIPE_FORMAT_NONE) return out;
    const struct util_format_description *d = util_format_description(p);
    const struct pan_blendable_format *b = GENX(pan_blendable_format_from_pipe_format)(p);
    out.ok = true;
    out.no_target = f == MF_FORMAT_RGB9E5 || bc_clump(f);
    out.side = d->block.height;
    out.srgb = util_format_is_srgb(p);
    out.astc8 = f == MF_FORMAT_ASTC_8X8 || f == MF_FORMAT_ASTC_8X8_SRGB;
    out.swizzle = G77_SWIZZLE_RGBA;
    out.cpp = d->block.bits / 8;
    out.texture = GENX(pan_format_from_pipe_format)(p)->hw;
    out.clump = bc_clump(f);
    if (out.clump) return out;
    out.clump = util_logbase2(out.cpp); /* RAW8, 16, 32, 64, 128 */
    if (b->internal) {
        out.internal = b->internal;
        out.writeback = b->writeback;
        out.tile_format = b->bifrost[0];
        out.tile_bytes = b->internal == MALI_COLOR_BUFFER_INTERNAL_FORMAT_RGBA16F ? 8
                         : b->internal == MALI_COLOR_BUFFER_INTERNAL_FORMAT_R16F  ? 2
                                                                                  : 4;
        out.swizzle = d->swizzle[0] == PIPE_SWIZZLE_Z ? G77_SWIZZLE_BGRA : G77_SWIZZLE_RGBA;
        out.no_average =
            util_format_is_float16(p) ||
            p == PIPE_FORMAT_R11G11B10_FLOAT; /* the second is not in Mesa's list; measured on the MT6893 */
    } else {
        static const uint8_t writeback[] = {0, 1, 3, 5, 7}; /* RAW8, 16, 32, 64, 128 */
        out.bits = true;
        out.raw = util_format_is_pure_integer(p);
        out.internal = MALI_COLOR_BUFFER_INTERNAL_FORMAT_RAW8 + out.clump;
        out.writeback = writeback[out.clump];
        out.tile_format = out.texture;
        out.tile_bytes = out.cpp;
    }
    return out;
}

void mfv9_clear_bits(enum mf_format f, const double c[4], uint32_t w[4]) {
    const enum pipe_format p = pipe_format(f);
    const uint32_t bytes = util_format_get_blocksize(p);
    union pipe_color_union v;
    uint8_t one[16] = {0};
    for (int i = 0; i < 4; i++) {
        if (!util_format_is_pure_integer(p))
            v.f[i] = (float)c[i];
        else if (util_format_is_pure_uint(p))
            v.ui[i] = c[i] > 0 ? c[i] < 4294967295.0 ? (uint32_t)c[i] : UINT32_MAX : 0;
        else
            v.i[i] = c[i] > -2147483648.0 ? c[i] < 2147483647.0 ? (int32_t)c[i] : INT32_MAX : INT32_MIN;
    }
    util_format_pack_rgba(p, one, &v, 1);
    for (uint32_t i = 0; i < 16; i++)
        ((uint8_t *)w)[i] = one[i % bytes];
}

uint32_t mfv9_float_format(unsigned n) {
    static const uint16_t p[] = {PIPE_FORMAT_R32_FLOAT, PIPE_FORMAT_R32G32_FLOAT, PIPE_FORMAT_R32G32B32_FLOAT,
                                 PIPE_FORMAT_R32G32B32A32_FLOAT};
    return GENX(pan_format_from_pipe_format)(p[(n - 1) & 3])->hw;
}

uint32_t mfv9_attribute_format(uint8_t type, unsigned n) {
#define ROW(b, t)                                                                                            \
    {                                                                                                        \
        PIPE_FORMAT_R##b##_##t, PIPE_FORMAT_R##b##G##b##_##t, PIPE_FORMAT_R##b##G##b##B##b##_##t,            \
            PIPE_FORMAT_R##b##G##b##B##b##A##b##_##t                                                         \
    }
    static const uint16_t p[][4] = {[MF_ATTR_FLOAT] = ROW(32, FLOAT),
                                    [MF_ATTR_HALF] = ROW(16, FLOAT),
                                    [MF_ATTR_UBYTE_NORM] = ROW(8, UNORM),
                                    [MF_ATTR_BYTE_NORM] = ROW(8, SNORM),
                                    [MF_ATTR_USHORT_NORM] = ROW(16, UNORM),
                                    [MF_ATTR_SHORT_NORM] = ROW(16, SNORM),
                                    [MF_ATTR_UINT] = ROW(32, UINT),
                                    [MF_ATTR_INT] = ROW(32, SINT),
                                    [MF_ATTR_USHORT] = ROW(16, UINT),
                                    [MF_ATTR_UBYTE] = ROW(8, UINT),
                                    [MF_ATTR_UBYTE_SCALED] = ROW(8, USCALED),
                                    [MF_ATTR_SHORT] = ROW(16, SINT),
                                    [MF_ATTR_BYTE] = ROW(8, SINT)};
#undef ROW
    switch (type) {
    case MF_ATTR_RGB10A2_UNORM:
        return GENX(pan_format_from_pipe_format)(PIPE_FORMAT_R10G10B10A2_UNORM)->hw;
    case MF_ATTR_RGB10A2_SNORM:
        return GENX(pan_format_from_pipe_format)(PIPE_FORMAT_R10G10B10A2_SNORM)->hw;
    case MF_ATTR_BGRA8_UNORM:
        return GENX(pan_format_from_pipe_format)(PIPE_FORMAT_B8G8R8A8_UNORM)->hw;
    case MF_ATTR_RG11B10F:
        return GENX(pan_format_from_pipe_format)(PIPE_FORMAT_R11G11B10_FLOAT)->hw;
    case MF_ATTR_RGB9E5F:
        return GENX(pan_format_from_pipe_format)(PIPE_FORMAT_R9G9B9E5_FLOAT)->hw;
    }
    return GENX(pan_format_from_pipe_format)(p[type < ARRAY_SIZE(p) ? type : 0][(n - 1) & 3])->hw;
}

uint32_t mf_shader_threads(const struct mf_shader *sh) {
    return sh->prog_data ? (mfv9_program(sh)->p.work_regs <= 32 ? 2 : 1) : 0; /* full or half thread count */
}

static void keep_final(void *ctx, nir_shader *s) {
    struct blob *out = ctx;
    out->size = 0; /* the last call counts */
    nir_serialize(out, s, true);
}
static uint64_t hash(const uint8_t *p, size_t n) {
    uint64_t h = 0xcbf29ce484222325;
    while (n--)
        h = (h ^ *p++) * 0x100000001b3;
    return h;
}

/* ---- the cache on disk: what the code generator made ---- */
struct stored {
    struct a2m_program p; /* 'code' says nothing */
    struct pan_varying_layout varyings;
    uint32_t nir_bytes; /* behind the code: for the software GPU. An entry without it is of no use there. */
};

static void key_of(struct mfv9_cache_key *k, nir_shader *s, const struct pan_varying_layout *varyings,
                   const struct a2m_options *o) {
    struct blob b;
    blob_init(&b);
    nir_serialize(&b, s, true);
    mfv9_cache_key(k, "program");
    mfv9_cache_key_add(k, b.data, b.size);
    const uint32_t options[] = {s->info.stage, o->push_buffers.mask[0], o->raw_targets, o->preload, b.out_of_memory};
    blob_finish(&b);
    mfv9_cache_key_add(k, options, sizeof(options));
    if (o->push_buffers.mask[1] | o->push_buffers.mask[2])
        mfv9_cache_key_add(k, &o->push_buffers, sizeof(o->push_buffers));
    if (o->samples4) mfv9_cache_key_add(k, "samples 4", 9); /* the others keep the key they had */
    if (varyings && s->info.stage != MESA_SHADER_VERTEX) mfv9_cache_key_add(k, varyings, sizeof(*varyings));
    const nir_lower_blend_options *blend = o->blend;
    for (int i = 0; blend && i < 8; i++) { /* the fields: what is between them may be anything */
        const nir_lower_blend_rt *r = &blend->rt[i];
        const uint32_t f[] = {r->format,         r->colormask,  r->rgb.func,         r->rgb.src_factor,
                              r->rgb.dst_factor, r->alpha.func, r->alpha.src_factor, r->alpha.dst_factor};
        mfv9_cache_key_add(k, f, sizeof(f));
    }
}

static bool restore(struct mf_device *dev, struct mfv9_cache_key *k, struct a2m_program *p,
                    struct pan_varying_layout *varyings, struct blob *final) {
    size_t n = 0;
    struct stored *e = mfv9_cache_read(dev, k, &n);
    bool ok = e && n > sizeof(*e) && e->p.size && n == sizeof(*e) + (size_t)e->p.size + e->nir_bytes &&
              (!mfv9_keep_nir || e->nir_bytes);
    uint8_t *code = ok ? malloc(e->p.size) : NULL;
    if (code) {
        *p = e->p;
        p->code = memcpy(code, e + 1, e->p.size);
        if (varyings && p->stage == MESA_SHADER_VERTEX) *varyings = e->varyings;
        if (mfv9_keep_nir) blob_write_bytes(final, (uint8_t *)(e + 1) + e->p.size, e->nir_bytes);
    }
    free(e);
    return code;
}

static void keep(struct mf_device *dev, const struct mfv9_cache_key *k, const struct a2m_program *p,
                 const struct pan_varying_layout *varyings, const struct blob *final) {
    const size_t n = sizeof(struct stored) + p->size + final->size;
    struct stored *e = final->out_of_memory ? NULL : calloc(1, n);
    if (!e) return;
    e->p = *p;
    e->p.code = NULL;
    if (varyings) e->varyings = *varyings;
    e->nir_bytes = (uint32_t) final->size;
    memcpy(e + 1, p->code, p->size);
    if (final->size) memcpy((uint8_t *)(e + 1) + p->size, final->data, final->size);
    mfv9_cache_write(dev, k, e, n);
}

char
    mfv9_refusal[160]; /* why the last shader was refused, for the message; two at once may mix their texts */

/* consumes 's' */
static bool build_for(struct mf_device *dev, nir_shader *s, struct pan_varying_layout *varyings,
                      const struct a2m_options *options, bool points, struct mf_shader *out, FILE *log) {
    struct mfv9_program *g = calloc(1, sizeof(*g));
    if (!g) {
        ralloc_free(s);
        return false;
    }
    char err[256] = "";
    struct blob final;
    blob_init(&final);
    struct a2m_options o = *options;
    if (mfv9_keep_nir) {
        o.final_nir = keep_final;
        o.ctx = &final;
    }
    MF_STALL(MF_STALL_COMPILE, 0);
    const uint64_t t0 = mf_perf_now_ns();
    struct mfv9_cache_key key;
    /* nir_builder marks every shader as Mesa's own; for those Mesa leaves out the second copy without the point size.
     * Before the key: the mark is part of it. */
    if (s->info.stage == MESA_SHADER_VERTEX &&
        nir_find_variable_with_location(s, nir_var_shader_out, VARYING_SLOT_PSIZ))
        s->info.internal = false;
    key_of(&key, s, varyings, options);
    const bool cached = restore(dev, &key, &g->p, varyings, &final);
    if (cached)
        ralloc_free(s);
    else if (!a2m_compile_ex(s, varyings, &o, &g->p, err, sizeof(err)) || g->p.tls_size > MFV9_MAX_STACK) {
        snprintf(mfv9_refusal, sizeof(mfv9_refusal), "%s (%u bytes per thread)",
                 err[0] ? err : "too much thread storage", g->p.tls_size);
        if (log) fprintf(log, "mfv9: %s\n", mfv9_refusal);
        goto fail;
    }
    if (!cached) keep(dev, &key, &g->p, varyings, &final);
    const uint32_t descriptors = (g->p.size + 63) & ~63u;
    struct mf_bo *bo =
        final.out_of_memory ? NULL : mf_bo_create(dev, descriptors + 128 + final.size, "shader");
    if (!bo) goto fail;
    if (final.size) {
        *(struct mfv9_nir *)((uint8_t *)bo->map + descriptors + 64) =
            (struct mfv9_nir){MFV9_NIR_MAGIC, final.size, hash(final.data, final.size)};
        memcpy((uint8_t *)bo->map + descriptors + 128, final.data, final.size);
    }
    blob_finish(&final);
    memcpy(bo->map, g->p.code, g->p.size);
    if (g->p.stage == MESA_SHADER_FRAGMENT && mfv9_edge("nodiscard")) { /* helper pixels run to the end */
        int n = 0;
        for (uint64_t *i = bo->map, *end = i + g->p.size / 8; i < end; i++)
            if ((*i >> 59 & 15) == 13) *i &= ~(15ull << 59), n++;
        fprintf(stderr, "nodiscard: %d instructions\n", n);
    }
    const unsigned stage = g->p.stage == MESA_SHADER_FRAGMENT  ? G77_STAGE_FRAGMENT
                           : g->p.stage == MESA_SHADER_COMPUTE ? G77_STAGE_COMPUTE
                                                               : G77_STAGE_VERTEX;
    uint32_t *d = (uint32_t *)((uint8_t *)bo->map + descriptors);
    g->points_wanted = points;
    g->points = points && g->p.triangles_offset; /* the code is there twice; the first writes a size */
    g77_program(
        d, &(struct g77_program){.binary = bo->offset + (g->points ? 0 : g->p.triangles_offset),
                                 .stage = stage,
                                 .registers = g->p.work_regs,
                                 .preload = (uint32_t)(g->p.preload >> 48),
                                 .helper_threads = g->p.needs_helpers ||
                                                   (stage == G77_STAGE_FRAGMENT && mfv9_edge("helpers"))});
    if (mfv9_edge("ftz")) d[0] |= 1u << 17;
    g->program_va = bo->offset + descriptors;
    if (g->p.secondary_offset) {
        g77_program(d + 8, &(struct g77_program){.binary = bo->offset + g->p.secondary_offset,
                                                 .stage = stage,
                                                 .registers = g->p.secondary_regs,
                                                 .full_warps = 1,
                                                 .preload = (uint32_t)(g->p.secondary_preload >> 48)});
        g->varying_program_va = g->program_va + 32;
        g->varying_bytes = varyings ? varyings->generic_size_B : 0;
    }
    /* written once: cleaned here, and never again before a job */
    if (dev->ops->bo_sync && dev->ops->bo_sync(dev->backend, bo)) bo->no_sync = true, bo->used = bo->size;
    *out = (struct mf_shader){
        .stage = g->p.stage, .bo = bo, .qpu_count = g->p.instrs, .prog_data = (struct v3d_prog_data *)g};
    mf_perf_record_compile(cached ? 0 : mf_perf_now_ns() - t0, mf_perf_now_ns() - t0, cached, cached, false);
    return true;
fail:
    blob_finish(&final);
    a2m_program_finish(&g->p);
    free(g);
    return false;
}

static bool build(struct mf_device *dev, nir_shader *s, struct pan_varying_layout *varyings,
                  const struct a2m_options *options, struct mf_shader *out, FILE *log) {
    return build_for(dev, s, varyings, options, false, out, log);
}

void mf_shader_destroy(struct mf_device *dev, struct mf_shader *sh) {
    struct mfv9_program *g = mfv9_program(sh);
    mf_bo_destroy(dev, sh->bo);
    if (g) {
        for (struct mfv9_variant *v = g->variants, *next; v; v = next) {
            next = v->next;
            mf_shader_destroy(dev, &v->sh);
            free(v);
        }
        ralloc_free(g->source);
        free(g->varyings); /* the vertex shader only reads it while it is built */
        a2m_program_finish(&g->p);
        free(g);
    }
    memset(sh, 0, sizeof(*sh));
}

/* The compositor's parameters (uniform buffer 1) are written before the draw is encoded and not after, so
 * they can go into the draw's constants. Nothing is known about other shaders' buffers. */
static struct a2m_buffers push_buffers(const nir_shader *s) {
    return (struct a2m_buffers){{s->info.name && !strncmp(s->info.name, "mfws", 4) ? 1u << 1 : 0}};
}

/* the buffers that 's' reads at fixed places; a draw may know what is there (mf_draw.fixed) */
static struct a2m_buffers constants_of(nir_shader *s) {
    struct a2m_buffers m = {0};
    if (push_buffers(s).mask[0]) return m;
    nir_foreach_function_impl(impl, s) nir_foreach_block(block, impl) nir_foreach_instr(i, block) {
        if (i->type != nir_instr_type_intrinsic) continue;
        const nir_intrinsic_instr *in = nir_instr_as_intrinsic(i);
        if (in->intrinsic != nir_intrinsic_load_ubo || !nir_src_is_const(in->src[0]) ||
            !nir_src_is_const(in->src[1]))
            continue;
        const uint32_t n = nir_src_as_uint(in->src[0]);
        if (n < A2M_BUFFERS) m.mask[n / 32] |= 1u << n % 32;
    }
    return m;
}

/* a vertex shader, with what its variants need; consumes 's' */
static bool build_vertex(struct mf_device *dev, nir_shader *s, struct pan_varying_layout *l, bool points,
                         struct mf_shader *out, FILE *log) {
    nir_shader *source = nir_shader_clone(NULL, s);
    if (!build_for(dev, s, l, &(struct a2m_options){.push_buffers = push_buffers(s)}, points, out, log)) {
        ralloc_free(source);
        return false;
    }
    struct mfv9_program *g = mfv9_program(out);
    g->constants = constants_of(source);
    g->source = source;
    g->varyings = malloc(sizeof(*l));
    if (g->varyings) *g->varyings = *l;
    return true;
}

static uint32_t raw_targets(const enum mf_format *f, uint32_t n) {
    uint32_t m = 0;
    for (uint32_t i = 0; i < n; i++)
        m |= (uint32_t)mfv9_format(f[i]).raw << i;
    return m;
}

/* consumes 'fs'; 'l' too, if it succeeds */
static bool build_fragment(struct mf_device *dev, nir_shader *fs, struct pan_varying_layout *l,
                           const enum mf_format *formats, uint32_t nrt, bool samples4, struct mf_shader *out,
                           FILE *log) {
    nir_shader *source = nir_shader_clone(NULL, fs);
    const struct a2m_options o = {
        .push_buffers = push_buffers(fs), .raw_targets = raw_targets(formats, nrt), .samples4 = samples4};
    if (!build(dev, fs, l, &o, out, log)) {
        ralloc_free(source);
        return false;
    }
    struct mfv9_program *g = mfv9_program(out);
    g->constants = constants_of(source);
    g->source = source;
    g->varyings = l;
    g->targets = nrt;
    g->samples4 = samples4;
    memcpy(g->formats, formats, nrt * sizeof(formats[0]));
    return true;
}

static bool compile(struct mf_device *dev, nir_shader *vs, nir_shader *fs, uint32_t num_vattrs,
                    const uint8_t *components, const enum mf_format *formats, uint32_t nrt,
                    struct mf_render_pipeline *out, FILE *log) {
    memset(out, 0, sizeof(*out));
    out->num_vattrs = num_vattrs;
    memcpy(out->vattr_components, components, num_vattrs);
    struct pan_varying_layout *l = calloc(1, sizeof(*l));
    for (uint32_t i = 0; i < nrt; i++)
        if (!mfv9_format(formats[i]).ok) goto fail;
    if (!l) goto fail;
    nir_shader *v = vs;
    vs = NULL;
    if (!build_vertex(dev, v, l, false, &out->vs, log)) goto fail;
    nir_shader *f = fs;
    fs = NULL;
    if (!build_fragment(dev, f, l, formats, nrt, false, &out->fs, log)) goto fail;
    return true;
fail:
    ralloc_free(vs);
    ralloc_free(fs);
    free(l);
    mf_shader_destroy(dev, &out->vs);
    return false;
}

bool mf_pipeline_compile(struct mf_device *dev, nir_shader *vs, nir_shader *fs, uint32_t num_vattrs,
                         const uint8_t *components, bool swap_rb, bool blend, struct mf_render_pipeline *out,
                         FILE *log) {
    (void)swap_rb;                                  /* the target descriptor orders the channels */
    const enum mf_format f = MF_FORMAT_RGBA8_UNORM; /* any that is not raw: they share the code */
    const bool ok = compile(dev, vs, fs, num_vattrs, components, &f, 1, out, log);
    out->blend_enable = blend;
    return ok;
}
bool mf_pipeline_compile_uint(struct mf_device *dev, nir_shader *vs, nir_shader *fs, uint32_t num_vattrs,
                              const uint8_t *components, struct mf_render_pipeline *out, FILE *log) {
    const enum mf_format f = MF_FORMAT_R32_UINT;
    const bool ok = compile(dev, vs, fs, num_vattrs, components, &f, 1, out, log);
    out->rt_uint = true;
    return ok;
}
bool mf_pipeline_compile_xr10_2p(struct mf_device *dev, nir_shader *vs, nir_shader *fs, uint32_t num_vattrs,
                                 const uint8_t *components, struct mf_render_pipeline *out, FILE *log) {
    const enum mf_format f[2] = {MF_FORMAT_R32_UINT, MF_FORMAT_R8_UINT};
    const bool ok = compile(dev, vs, fs, num_vattrs, components, f, 2, out, log);
    out->rt_uint = true;
    return ok;
}
bool mf_pipeline_compile_targets(struct mf_device *dev, nir_shader *vs, nir_shader *fs, uint32_t num_vattrs,
                                 const uint8_t *components, const enum mf_format *formats, uint32_t nrt,
                                 uint32_t tex_32bit_mask, struct mf_render_pipeline *out, FILE *log) {
    (void)tex_32bit_mask; /* a property of V3D's texture unit */
    if (nrt > MF_MAX_RTS) {
        ralloc_free(vs);
        ralloc_free(fs);
        return false;
    }
    return compile(dev, vs, fs, num_vattrs, components, formats, nrt, out, log);
}
void mf_pipeline_destroy(struct mf_device *dev, struct mf_render_pipeline *p) {
    mf_shader_destroy(dev, &p->vs);
    mf_shader_destroy(dev, &p->fs);
    memset(p, 0, sizeof(*p));
}

/* ---- pipelines in steps ----
 * A fragment shader's inputs have their places from the vertex shader's outputs here. So it waits for that one, and what
 * other back ends do side by side happens in mf_pipeline_compile_vs_with_cs(). There is no coordinate shader. */
bool mf_pipeline_compile_fs_targets_cb(struct mf_device *dev, nir_shader *fs, uint32_t num_vattrs,
                                       const uint8_t *components, const enum mf_format *formats, uint32_t nrt,
                                       uint32_t tex_32bit_mask, const struct mf_fs_ms *ms,
                                       mf_fs_inputs_cb inputs_cb, void *cb_ctx,
                                       struct mf_render_pipeline *out, FILE *log) {
    (void)dev, (void)tex_32bit_mask, (void)inputs_cb, (void)cb_ctx;
    memset(out, 0, sizeof(*out));
    const char *no = nrt > MF_MAX_RTS            ? "number of targets"
                     : num_vattrs > MF_MAX_ATTRS ? "vertex attributes"
                     : !ms                       ? NULL
                     : ms->alpha_to_one          ? "alpha to one"
                                                 : NULL;
    for (uint32_t i = 0; i < nrt && !no; i++) {
        const struct mfv9_format f = mfv9_format(formats[i]);
        if (!f.ok || f.no_target || f.astc8) no = "a target's format";
    }
    struct mfv9_program *g = no ? NULL : calloc(1, sizeof(*g));
    if (!g) {
        snprintf(mfv9_refusal, sizeof(mfv9_refusal), "%s: not on this GPU", no ? no : "memory");
        if (log) fprintf(log, "mfv9: %s: %s\n", fs->info.name ? fs->info.name : "?", mfv9_refusal);
        ralloc_free(fs);
        return false;
    }
    out->num_vattrs = num_vattrs;
    memcpy(out->vattr_components, components, num_vattrs);
    /* No such unit here: the distances come to the pixels like every other output, and those with a negative one go. */
    if (ms && ms->clip_distances) nir_lower_clip_fs(fs, (1u << ms->clip_distances) - 1, false, true);
    g->source = fs;
    g->targets = nrt;
    g->points = ms && ms->points;
    g->samples4 = ms && ms->msaa;
    g->alpha_to_coverage = ms && ms->msaa && ms->alpha_to_coverage;
    memcpy(g->formats, formats, nrt * sizeof(formats[0]));
    out->fs.prog_data = (void *)g;
    return true;
}

bool mf_pipeline_compile_vs_with_cs(struct mf_device *dev, nir_shader *vs, struct mf_shader *cs,
                                    struct mf_render_pipeline *out, FILE *log) {
    (void)cs;
    struct mfv9_program *waiting = mfv9_program(&out->fs);
    nir_shader *fs = waiting->source;
    waiting->source = NULL;
    out->fs.prog_data = NULL;
    struct pan_varying_layout *l = calloc(1, sizeof(*l));
    bool ok = l && build_vertex(dev, vs, l, waiting->points, &out->vs, log);
    if (!l) ralloc_free(vs);
    if (ok)
        ok = build_fragment(dev, fs, l, waiting->formats, waiting->targets, waiting->samples4, &out->fs, log);
    else
        ralloc_free(fs);
    if (ok) mfv9_program(&out->fs)->alpha_to_coverage = waiting->alpha_to_coverage;
    if (!ok) {
        mf_pipeline_destroy(dev, out);
        free(l);
    }
    free(waiting);
    return ok;
}

/* consumes 's' */
bool mf_compute_compile(struct mf_device *dev, nir_shader *s, uint32_t tex_32bit_mask,
                        struct mf_compute_pipeline *out, FILE *log) {
    (void)tex_32bit_mask;
    memset(out, 0, sizeof(*out));
    for (int i = 0; i < 3; i++)
        out->local_size[i] = s->info.workgroup_size[i];
    out->shared_size = s->info.shared_size;
    return build(dev, s, NULL, &(struct a2m_options){0}, &out->cs, log);
}

/* ---- loading a tile ------------------------------------------------------------------------------- */
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static struct mf_shader
    g_preload[2][MF_MAX_RTS]
             [1 << MF_MAX_RTS]; /* with 4 samples: the second; one device per process, as in the compositor */

/* what texture i holds for this pixel; with 4 samples, for this sample */
static nir_tex_instr *old_pixel(nir_builder *b, uint32_t i, bool integer, bool samples4) {
    nir_def *at = nir_u2u32(b, nir_load_pixel_coord(b));
    if (samples4) at = nir_vec3(b, nir_channel(b, at, 0), nir_channel(b, at, 1), nir_load_sample_id(b));
    nir_tex_instr *t = nir_tex_instr_create(b->shader, 2);
    t->op = nir_texop_txf;
    t->sampler_dim = GLSL_SAMPLER_DIM_2D;
    t->is_array = samples4;
    t->dest_type = integer ? nir_type_uint32 : nir_type_float32;
    t->texture_index = i;
    t->coord_components = at->num_components;
    t->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, at);
    t->src[1] = nir_tex_src_for_ssa(nir_tex_src_lod, nir_imm_int(b, 0));
    nir_def_init(&t->instr, &t->def, 4, 32);
    nir_builder_instr_insert(b, &t->instr);
    return t;
}

const struct mf_shader *mfv9_preload_shader(struct mf_device *dev, uint32_t targets, uint32_t raw,
                                            bool samples4) {
    if (targets < 1 || targets > MF_MAX_RTS) return NULL;
    pthread_mutex_lock(&g_lock);
    struct mf_shader *sh = &g_preload[samples4][targets - 1][raw & ((1u << MF_MAX_RTS) - 1)];
    if (!sh->bo) {
        nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, mf_nir_options(dev), "preload");
        for (uint32_t i = 0; i < targets; i++) {
            const bool integer = raw >> i & 1;
            nir_tex_instr *t = old_pixel(&b, i, integer, samples4);
            nir_variable *o = nir_variable_create(b.shader, nir_var_shader_out,
                                                  integer ? glsl_uvec4_type() : glsl_vec4_type(), "o");
            o->data.location = FRAG_RESULT_DATA0 + i;
            nir_store_var(&b, o, &t->def, 0xf);
        }
        if (!build(dev, b.shader, NULL,
                   &(struct a2m_options){.preload = true, .raw_targets = raw, .samples4 = samples4}, sh,
                   stderr))
            sh = NULL;
    }
    pthread_mutex_unlock(&g_lock);
    return sh && sh->bo ? sh : NULL;
}

/* The last draw of a tile: each of these targets gets the average of a pixel's 4 samples in all of them. */
const struct mf_shader *mfv9_average_shader(struct mf_device *dev, uint32_t targets) {
    static struct mf_shader shaders[1 << MF_MAX_RTS];
    if (!targets || targets >> MF_MAX_RTS) return NULL;
    pthread_mutex_lock(&g_lock);
    struct mf_shader *sh = &shaders[targets];
    if (!sh->bo) {
        nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, mf_nir_options(dev), "average");
        for (uint32_t i = 0; i < MF_MAX_RTS; i++) {
            if (!(targets >> i & 1)) continue;
            const nir_io_semantics io = {.location = FRAG_RESULT_DATA0 + i, .num_slots = 1};
            nir_def *how = nir_load_rt_conversion_pan(&b, .base = i, .src_type = nir_type_float32), *v[4];
            for (int s = 0; s < 4; s++)
                v[s] = nir_load_tile_pan(&b, 4, 32,
                                         pan_nir_tile_location_sample(&b, io.location, nir_imm_int(&b, s)),
                                         pan_nir_tile_default_coverage(&b), how,
                                         .dest_type = nir_type_float32, .io_semantics = io);
            nir_variable *o = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "o");
            o->data.location = io.location;
            nir_store_var(
                &b, o,
                nir_fmul_imm(&b, nir_fadd(&b, nir_fadd(&b, v[0], v[1]), nir_fadd(&b, v[2], v[3])), 0.25),
                0xf);
        }
        if (!build(dev, b.shader, NULL, &(struct a2m_options){.preload = true, .samples4 = true}, sh, stderr))
            sh = NULL;
    }
    pthread_mutex_unlock(&g_lock);
    return sh && sh->bo ? sh : NULL;
}

/* ---- blending -------------------------------------------------------------------------------------- */
static enum pipe_blendfactor factor(uint8_t f) {
    static const uint8_t map[] = {PIPE_BLENDFACTOR_ZERO,
                                  PIPE_BLENDFACTOR_ONE,
                                  PIPE_BLENDFACTOR_SRC_COLOR,
                                  PIPE_BLENDFACTOR_INV_SRC_COLOR,
                                  PIPE_BLENDFACTOR_DST_COLOR,
                                  PIPE_BLENDFACTOR_INV_DST_COLOR,
                                  PIPE_BLENDFACTOR_SRC_ALPHA,
                                  PIPE_BLENDFACTOR_INV_SRC_ALPHA,
                                  PIPE_BLENDFACTOR_DST_ALPHA,
                                  PIPE_BLENDFACTOR_INV_DST_ALPHA,
                                  PIPE_BLENDFACTOR_CONST_COLOR,
                                  PIPE_BLENDFACTOR_INV_CONST_COLOR,
                                  PIPE_BLENDFACTOR_CONST_ALPHA,
                                  PIPE_BLENDFACTOR_INV_CONST_ALPHA,
                                  PIPE_BLENDFACTOR_SRC_ALPHA_SATURATE};
    return f < ARRAY_SIZE(map) ? map[f] : PIPE_BLENDFACTOR_ONE;
}
static enum pipe_blend_func function(uint8_t f) {
    static const uint8_t map[] = {PIPE_BLEND_ADD, PIPE_BLEND_SUBTRACT, PIPE_BLEND_REVERSE_SUBTRACT,
                                  PIPE_BLEND_MIN, PIPE_BLEND_MAX};
    return f < ARRAY_SIZE(map) ? map[f] : PIPE_BLEND_ADD;
}

bool mfv9_blend_equation(const struct mfv9_blend *b, bool is_float, uint32_t *equation, bool *reads,
                         bool *opaque) {
    if (b->logic_op) return false;
    const struct pan_blend_equation e = {
        .blend_enable = b->enable,
        .is_float = is_float,
        .rgb_func = function(b->func[0]),
        .rgb_src_factor = factor(b->src[0]),
        .rgb_dst_factor = factor(b->dst[0]),
        .alpha_func = function(b->func[1]),
        .alpha_src_factor = factor(b->src[1]),
        .alpha_dst_factor = factor(b->dst[1]),
        .color_mask = b->mask,
    };
    if (!pan_blend_can_fixed_function(PAN_ARCH, e, pan_blend_supports_2src(PAN_ARCH)) ||
        pan_blend_constant_mask(e))
        return false;
    *equation = pan_pack_blend(e);
    *reads = pan_blend_reads_dest(e);
    *opaque = pan_blend_is_opaque(e);
    return true;
}

/* The shader for a draw. 'which': the targets that the shader blends, each as its entry of 'all' says. 'fixed': buffers whose
 * contents do not change any more, so constants from them come with the draw, without a load; NULL: none. */
const struct mf_shader *mfv9_variant(struct mf_device *dev, const struct mf_shader *fs, uint32_t which,
                                     const struct mfv9_blend *all, const struct a2m_buffers *fixed) {
    struct mfv9_program *g = mfv9_program(fs);
    uint32_t key[MF_MAX_RTS] = {0};
    struct a2m_buffers constants = {0};
    uint32_t any = 0;
    for (uint32_t i = 0; fixed && g->source && i < A2M_BUFFERS / 32; i++)
        any |= constants.mask[i] = g->constants.mask[i] & fixed->mask[i];
    if (!which && !any) return fs;
    if (!g->source) return NULL;
    for (uint32_t i = 0; i < MF_MAX_RTS; i++) {
        const struct mfv9_blend *b = &all[i];
        if (!(which >> i & 1)) continue;
        if (i >= g->targets || mfv9_format(g->formats[i]).raw) return NULL;
        key[i] = 1u << 31 | b->func[0] | b->src[0] << 3 | b->dst[0] << 7 | b->func[1] << 11 |
                 b->src[1] << 14 | b->dst[1] << 18 | b->mask << 22 | (uint32_t)b->logic_op << 26;
    }
    struct mf_shader *found = NULL;
    uint32_t others = 0;
    pthread_mutex_lock(&g_lock);
    for (struct mfv9_variant *v = g->variants; v && !found; v = v->next, others++)
        if (!memcmp(v->key, key, sizeof(key)) && !memcmp(&v->constants, &constants, sizeof(constants)))
            found = &v->sh;
    /* Compiling takes a few ms: not for a shader that is hardly used, and not again and again. */
    if (!found && any && ((g->draws++ < MFV9_DRAWS_BEFORE_VARIANT && !mfv9_edge("variantnow")) || others >= 8)) {
        pthread_mutex_unlock(&g_lock);
        return which ? mfv9_variant(dev, fs, which, all, NULL) : fs;
    }
    if (!found) {
        nir_lower_blend_options o = {0};
        for (uint32_t i = 0; i < MF_MAX_RTS; i++) {
            const struct mfv9_blend *b = &all[i];
            if (!key[i]) continue;
            const struct mfv9_format f = mfv9_format(g->formats[i]);
            o.rt[i].format = f.bits ? pipe_format(g->formats[i])
                             : f.internal >= G77_INTERNAL_R16F
                                 ? PIPE_FORMAT_R16G16B16A16_FLOAT
                                 : PIPE_FORMAT_R8G8B8A8_UNORM; /* what is clamped */
            o.rt[i].colormask = b->mask;
            if (b->logic_op) { /* all targets have the same */
                static const uint8_t op[] = {
                    PIPE_LOGICOP_COPY,        PIPE_LOGICOP_CLEAR,        PIPE_LOGICOP_SET,
                    PIPE_LOGICOP_COPY,        PIPE_LOGICOP_COPY_INVERTED, PIPE_LOGICOP_NOOP,
                    PIPE_LOGICOP_INVERT,      PIPE_LOGICOP_AND,          PIPE_LOGICOP_NAND,
                    PIPE_LOGICOP_OR,          PIPE_LOGICOP_NOR,          PIPE_LOGICOP_XOR,
                    PIPE_LOGICOP_EQUIV,       PIPE_LOGICOP_AND_REVERSE,  PIPE_LOGICOP_AND_INVERTED,
                    PIPE_LOGICOP_OR_REVERSE,  PIPE_LOGICOP_OR_INVERTED};
                o.logicop_enable = true;
                o.logicop_func = op[b->logic_op < ARRAY_SIZE(op) ? b->logic_op : 0];
            }
            o.rt[i].rgb =
                (nir_lower_blend_channel){function(b->func[0]), factor(b->src[0]), factor(b->dst[0])};
            o.rt[i].alpha =
                (nir_lower_blend_channel){function(b->func[1]), factor(b->src[1]), factor(b->dst[1])};
        }
        struct mfv9_variant *v = calloc(1, sizeof(*v));
        nir_shader *s = nir_shader_clone(NULL, g->source);
        struct pan_varying_layout layout = {0};
        const bool vertex = g->p.stage == MESA_SHADER_VERTEX;
        if (g->varyings) layout = *g->varyings;
        const struct a2m_options a = {.push_buffers = any ? constants : push_buffers(s),
                                      .raw_targets = raw_targets(g->formats, g->targets),
                                      .samples4 = g->samples4,
                                      .blend = which ? &o : NULL};
        if (!v)
            ralloc_free(s);
        else if (build_for(dev, s, vertex ? &layout : g->varyings, &a, g->points_wanted, &v->sh, stderr)) {
            memcpy(v->key, key, sizeof(key));
            v->constants = constants;
            v->next = g->variants;
            g->variants = v;
            found = &v->sh;
            if (vertex && memcmp(&layout, g->varyings, sizeof(layout))) /* cannot be: the outputs are the same */
                g->constants = (struct a2m_buffers){0}, found = NULL;
        } else {
            free(v);
        }
        if (!found && any) { /* it does without */
            g->constants = (struct a2m_buffers){0};
            pthread_mutex_unlock(&g_lock);
            return which ? mfv9_variant(dev, fs, which, all, NULL) : fs;
        }
    }
    pthread_mutex_unlock(&g_lock);
    return found;
}
/* texture 0 holds depth, texture 1 stencil */
const struct mf_shader *mfv9_preload_depth_shader(struct mf_device *dev, bool depth, bool stencil,
                                                  bool samples4, bool depth16) {
    static struct mf_shader shaders[16];
    depth16 = depth16 && depth;
    if (!depth && !stencil) return NULL;
    pthread_mutex_lock(&g_lock);
    struct mf_shader *sh = &shaders[depth | stencil << 1 | samples4 << 2 | depth16 << 3];
    if (!sh->bo) {
        nir_builder b =
            nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, mf_nir_options(dev), "preload depth");
        for (uint32_t i = 0; i < 2; i++) {
            if (!(i ? stencil : depth)) continue;
            nir_tex_instr *t = old_pixel(&b, i, true, samples4);
            nir_variable *o =
                nir_variable_create(b.shader, nir_var_shader_out, i ? glsl_int_type() : glsl_float_type(),
                                    i ? "stencil" : "depth");
            o->data.location = i ? FRAG_RESULT_STENCIL : FRAG_RESULT_DEPTH;
            nir_def *v = nir_channel(&b, &t->def, 0); /* the bits, for depth too */
            if (!i && depth16) v = nir_fdiv_imm(&b, nir_u2f32(&b, v), 65535.0);
            nir_store_var(&b, o, v, 1);
        }
        if (!build(dev, b.shader, NULL, &(struct a2m_options){.preload = true, .samples4 = samples4}, sh,
                   stderr))
            sh = NULL;
    }
    pthread_mutex_unlock(&g_lock);
    return sh && sh->bo ? sh : NULL;
}
