/* SPDX-License-Identifier: MIT */
/* See air2mali.h. The order of the passes, and what the code generator wants to be told, are after its callers in Mesa:
 * src/panfrost/vulkan/panvk_vX_shader.c (MIT; Copyright (C) 2021 Collabora Ltd., 2025 Arm Ltd., 2019-2026 Google LLC, 2015 Intel
 * Corporation). */
#include "air2mali.h"
#include "air2nir.h"

#include <stdlib.h>
#include <string.h>

#include "compiler/glsl_types.h"
#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"
#include "compiler/nir/nir_lower_blend.h"
#include "util/ralloc.h"
#include "util/shader_stats.h"
#include "util/u_dynarray.h"
#include "panfrost/compiler/pan_compiler.h"
#include "panfrost/compiler/pan_nir.h"
#include "panfrost/model/pan_model.h"

enum { ARCH = 9 };
/* product 9.0.0, r0p1: Mali-G77 as the MT6893 has it */
static const uint64_t G77_ID = 0x90800010u;

static const struct pan_model *g77_model(void) {
    return pan_get_model(G77_ID, 0, 9, 0);
}

/* air2nir asks its device for the NIR options. Here there is one device. */
const struct nir_shader_compiler_options *mf_nir_options(struct mf_device *dev) {
    (void)dev;
    return pan_get_nir_shader_compiler_options(ARCH, MESA_SHADER_FRAGMENT, false);
}

/* Framebuffer fetch: air2nir reads one component at a time the way V3D wants it.
 * Mali reads the whole pixel from the tile buffer. */
struct fetch {
    uint32_t raw;
    bool used;
    nir_def *pixel[8]; /* read once, at the start */
};
static bool lower_fetch(nir_builder *b, nir_intrinsic_instr *in, void *data) {
    struct fetch *f = data;
    if (in->intrinsic != nir_intrinsic_load_tlb_color_brcm) return false;
    const unsigned rt = nir_src_as_uint(in->src[0]);
    if (rt >= ARRAY_SIZE(f->pixel)) return false;
    nir_def *px = f->pixel[rt];
    if (!px) {
        b->cursor = nir_before_impl(b->impl);
        px = f->pixel[rt] = nir_load_output(
            b, 4, 32, nir_imm_int(b, 0), .base = 0, .component = 0,
            .dest_type = f->raw >> rt & 1 ? nir_type_uint32 : nir_type_float32,
            .io_semantics = {.location = FRAG_RESULT_DATA0 + rt, .num_slots = 1, .fb_fetch_output = true});
    }
    b->cursor = nir_before_instr(&in->instr);
    nir_def_replace(&in->def, nir_channel(b, px, nir_intrinsic_component(in)));
    f->used = true;
    return true;
}

/* What V3D's fragment shaders get as varyings and Mali's as system values. */
static bool lower_fixed_inputs(nir_builder *b, nir_intrinsic_instr *in, void *data) {
    (void)data;
    if (in->intrinsic != nir_intrinsic_load_input && in->intrinsic != nir_intrinsic_load_interpolated_input)
        return false;
    b->cursor = nir_before_instr(&in->instr);
    nir_def *v;
    switch (nir_intrinsic_io_semantics(in).location) {
    case VARYING_SLOT_FACE:
        v = nir_load_front_face(b, 1);
        break;
    case VARYING_SLOT_POS:
        /* it becomes load_pixel_coord, a whole number; the shader wants the middle of the pixel */
        v = nir_fadd(b, nir_load_frag_coord(b), nir_imm_vec4(b, 0.5, 0.5, 0, 0));
        if (b->shader->info.fs
                .uses_sample_shading) { /* or the sample's place, as V3D has it: air2nir.c asks for the middle where it wants that */
            nir_def *id = nir_load_sample_id(b), *at = nir_imm_vec2(b, 0.625, 0.875); /* g77_sample_table() */
            at = nir_bcsel(b, nir_ieq_imm(b, id, 2), nir_imm_vec2(b, 0.125, 0.625), at);
            at = nir_bcsel(b, nir_ieq_imm(b, id, 1), nir_imm_vec2(b, 0.875, 0.375), at);
            at = nir_bcsel(b, nir_ieq_imm(b, id, 0), nir_imm_vec2(b, 0.375, 0.125), at);
            nir_def *c = nir_load_frag_coord(b);
            v = nir_vec4(b, nir_fadd(b, nir_channel(b, c, 0), nir_channel(b, at, 0)),
                         nir_fadd(b, nir_channel(b, c, 1), nir_channel(b, at, 1)), nir_channel(b, c, 2),
                         nir_channel(b, c, 3));
        }
        break;
    case VARYING_SLOT_PNTC:
        /* air2nir.c expects V3D's, whose y grows upward. Here it grows downward, as Metal's does: the framebuffer's
         * "origin max Y" is off. */
        v = nir_load_point_coord(b);
        v = nir_vec2(b, nir_channel(b, v, 0), nir_fsub_imm(b, 1.0, nir_channel(b, v, 1)));
        break;
    default:
        return false;
    }
    if (v->bit_size == 1) v = nir_b2iN(b, v, in->def.bit_size);
    v = nir_channels(b, v, nir_component_mask(in->def.num_components) << nir_intrinsic_component(in));
    nir_def_replace(&in->def, v);
    return true;
}

/* a pass with one sample: it is number 0 */
static bool one_sample(nir_builder *b, nir_intrinsic_instr *in, void *data) {
    (void)data;
    if (in->intrinsic != nir_intrinsic_load_sample_id) return false;
    b->cursor = nir_before_instr(&in->instr);
    nir_def_replace(&in->def, nir_imm_int(b, 0));
    return true;
}
/* Reading the tile buffer, with 4 samples: this one. Mesa reads the first. */
static bool read_sample(nir_builder *b, nir_intrinsic_instr *in, void *data) {
    (void)data;
    if (in->intrinsic != nir_intrinsic_load_output) return false;
    const unsigned at = nir_intrinsic_io_semantics(in).location;
    b->cursor = nir_before_instr(&in->instr);
    nir_def *conversion = nir_load_rt_conversion_pan(b, .base = at - FRAG_RESULT_DATA0,
                                                     .src_type = nir_intrinsic_dest_type(in));
    nir_def_replace(&in->def, nir_load_tile_pan(b, in->def.num_components, in->def.bit_size,
                                                pan_nir_tile_location_sample(b, at, nir_load_sample_id(b)),
                                                pan_nir_tile_default_coverage(b), conversion,
                                                .dest_type = nir_intrinsic_dest_type(in),
                                                .io_semantics = nir_intrinsic_io_semantics(in)));
    return true;
}

/* The hardware counts a job's threadgroups from 0. A long dispatch runs as several jobs, each a part of it. */
static bool add_first_group(nir_builder *b, nir_intrinsic_instr *in, void *data) {
    (void)data;
    const bool thread = in->intrinsic == nir_intrinsic_load_global_invocation_id;
    if (!thread && in->intrinsic != nir_intrinsic_load_workgroup_id) return false;
    b->cursor = nir_after_instr(&in->instr);
    nir_def *first = nir_load_base_workgroup_id(b, in->def.bit_size);
    if (thread) {
        const uint16_t *n = b->shader->info.workgroup_size;
        first = nir_imul(b, first,
                         nir_vec3(b, nir_imm_intN_t(b, n[0], in->def.bit_size),
                                  nir_imm_intN_t(b, n[1], in->def.bit_size),
                                  nir_imm_intN_t(b, n[2], in->def.bit_size)));
    }
    nir_def *sum = nir_iadd(b, &in->def, first);
    nir_def_rewrite_uses_after(&in->def, sum);
    return true;
}

static nir_def *handle(nir_builder *b, unsigned table, nir_def *index) {
    return pan_nir_res_handle(b, table, 0, index);
}

/* Metal's slots to (table, index) handles. */
static bool lower_resources(nir_builder *b, nir_instr *instr, void *data) {
    (void)data;
    b->cursor = nir_before_instr(instr);
    if (instr->type == nir_instr_type_tex) {
        nir_tex_instr *tex = nir_instr_as_tex(instr);
        nir_def *to = nir_steal_tex_src(tex, nir_tex_src_texture_offset);
        nir_def *so = nir_steal_tex_src(tex, nir_tex_src_sampler_offset);
        nir_tex_instr_add_src(tex, nir_tex_src_texture_handle,
                              pan_nir_res_handle(b, A2M_TABLE_TEXTURE, tex->texture_index, to));
        nir_def *s = nir_tex_instr_need_sampler(tex)
                         ? pan_nir_res_handle(b, A2M_TABLE_SAMPLER, tex->sampler_index, so)
                         : pan_nir_res_handle(b, A2M_TABLE_SAMPLER, 0, NULL);
        nir_tex_instr_add_src(tex, nir_tex_src_sampler_handle, s);
        tex->texture_index = tex->sampler_index = 0;
        return true;
    }
    if (instr->type != nir_instr_type_intrinsic) return false;
    nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
    unsigned src = 0, table;
    switch (in->intrinsic) {
    case nir_intrinsic_load_ubo:
        table = A2M_TABLE_BUFFER;
        break;
    case nir_intrinsic_store_ssbo:
        src = 1;
        FALLTHROUGH;
    case nir_intrinsic_load_ssbo:
    case nir_intrinsic_ssbo_atomic:
    case nir_intrinsic_ssbo_atomic_swap:
        table = A2M_TABLE_STORAGE;
        break;
    case nir_intrinsic_image_load:
    case nir_intrinsic_image_store:
    case nir_intrinsic_image_atomic:
    case nir_intrinsic_image_atomic_swap:
    case nir_intrinsic_image_size:
        table = A2M_TABLE_IMAGE;
        break;
    case nir_intrinsic_load_input:
    case nir_intrinsic_load_interpolated_input:
        nir_intrinsic_set_base(in, pan_res_handle(A2M_TABLE_ATTR, nir_intrinsic_base(in)));
        return true;
    default:
        return false;
    }
    nir_src_rewrite(&in->src[src], handle(b, table, in->src[src].ssa));
    return true;
}

/* Values only the driver knows, from the FAU. The highest word used ends up in *data. */
static bool lower_sysvals(nir_builder *b, nir_intrinsic_instr *in, void *data) {
    unsigned at, n = in->def.num_components;
    switch (in->intrinsic) {
    case nir_intrinsic_load_viewport_scale:
        at = A2M_SYS_VIEWPORT_SCALE;
        break;
    case nir_intrinsic_load_viewport_offset:
        at = A2M_SYS_VIEWPORT_OFFSET;
        break;
    case nir_intrinsic_load_first_vertex:
    case nir_intrinsic_load_raw_vertex_offset:
        at = A2M_SYS_FIRST_VERTEX;
        break;
    case nir_intrinsic_load_base_instance:
        at = A2M_SYS_BASE_INSTANCE;
        break;
    case nir_intrinsic_load_noperspective_varyings_pan:
        at = A2M_SYS_NOPERSPECTIVE;
        break;
    case nir_intrinsic_load_rt_conversion_pan:
        at = A2M_SYS_RT_CONVERSION + nir_intrinsic_base(in);
        break;
    case nir_intrinsic_load_blend_const_color_rgba:
        at = A2M_SYS_BLEND_CONSTANT;
        break;
    case nir_intrinsic_load_num_workgroups:
        at = A2M_SYS_GROUPS;
        break;
    case nir_intrinsic_load_base_workgroup_id:
        at = A2M_SYS_BASE_GROUP;
        break;
    case nir_intrinsic_load_workgroup_size:
        at = A2M_SYS_GROUP_SIZE;
        break;
    default:
        return false;
    }
    b->cursor = nir_before_instr(&in->instr);
    nir_def *v = nir_load_push_constant(b, n, 32, nir_imm_int(b, 4 * at), .base = 0, .range = 0);
    nir_def_replace(&in->def, nir_u2uN(b, v, in->def.bit_size));
    unsigned *end = data;
    *end = MAX2(*end, at + n);
    return true;
}

/* Constants read at fixed places of buffers in 'push' go to the FAU. A buffer's words keep their order
 * there, so a load of several stays one load. */
#define PUSH_BUFFER_WORDS 256
struct push {
    struct a2m_buffers buffers;
    unsigned base, used;
    BITSET_DECLARE(read[A2M_BUFFERS], PUSH_BUFFER_WORDS);
    uint8_t at[A2M_BUFFERS][PUSH_BUFFER_WORDS];
};

static bool push_candidate(const struct push *p, nir_intrinsic_instr *in, unsigned *buffer, unsigned *word) {
    if (in->intrinsic != nir_intrinsic_load_ubo || in->def.bit_size != 32) return false;
    if (!nir_src_is_const(in->src[0]) || !nir_src_is_const(in->src[1])) return false;
    const uint32_t h = nir_src_as_uint(in->src[0]), offset = nir_src_as_uint(in->src[1]);
    *buffer = pan_res_handle_get_index(h);
    *word = offset / 4;
    return pan_res_handle_get_table(h) == A2M_TABLE_BUFFER && *buffer < A2M_BUFFERS &&
           (p->buffers.mask[*buffer / 32] >> *buffer % 32 & 1) && offset % 4 == 0 &&
           *word + in->def.num_components <= PUSH_BUFFER_WORDS;
}

static bool push_collect(nir_builder *b, nir_intrinsic_instr *in, void *data) {
    (void)b;
    struct push *p = data;
    unsigned buffer, word;
    if (push_candidate(p, in, &buffer, &word))
        for (unsigned i = 0; i < in->def.num_components; i++)
            BITSET_SET(p->read[buffer], word + i);
    return false;
}

static bool push_rewrite(nir_builder *b, nir_intrinsic_instr *in, void *data) {
    struct push *p = data;
    unsigned buffer, word;
    if (!push_candidate(p, in, &buffer, &word)) return false;
    for (unsigned i = 0; i < in->def.num_components; i++)
        if (p->at[buffer][word + i] != p->at[buffer][word] + i || !p->at[buffer][word + i]) return false;
    b->cursor = nir_before_instr(&in->instr);
    nir_def_replace(&in->def, nir_load_push_constant(b, in->def.num_components, 32,
                                                     nir_imm_int(b, 4 * (p->at[buffer][word] - 1)), .base = 0,
                                                     .range = 0));
    return true;
}

static unsigned slot_size(const struct glsl_type *t, bool bindless) {
    (void)bindless;
    return glsl_count_attribute_slots(t, false);
}

static uint32_t attribute_mask(nir_shader *s) {
    uint32_t mask = 0;
    nir_foreach_shader_in_variable(v, s) mask |= 1u << (v->data.location - VERT_ATTRIB_GENERIC0);
    return mask;
}

/* 'attributes': the vertex attributes the shader came with. A draw describes these one after the other, without room
 * for those between them; an unused one must not move the others either. */
static void io_locations(nir_shader *s, uint32_t attributes) {
    if (s->info.stage == MESA_SHADER_VERTEX) {
        nir_foreach_shader_in_variable(v, s) v->data.driver_location =
            util_bitcount(attributes & ((1u << (v->data.location - VERT_ATTRIB_GENERIC0)) - 1));
    } else {
        nir_assign_io_var_locations(s, nir_var_shader_in);
    }
    nir_assign_io_var_locations(s, nir_var_shader_out);
}

static const char *unit_name(const struct valhall_stats *v) {
    const struct {
        const char *n;
        float c;
    } u[] = {{"arithmetic", v->alu}, {"varying", v->v}, {"texture", v->t}, {"load/store", v->ls}};
    unsigned best = 0;
    for (unsigned i = 1; i < 4; i++)
        if (u[i].c > u[best].c) best = i;
    return u[best].n;
}

bool a2m_compile(nir_shader *s, struct pan_varying_layout *varyings, uint32_t push_buffers,
                 struct a2m_program *out, char *err, size_t err_size) {
    return a2m_compile_ex(s, varyings, &(struct a2m_options){.push_buffers.mask[0] = push_buffers}, out, err,
                          err_size);
}

bool a2m_compile_ex(nir_shader *s, struct pan_varying_layout *varyings, const struct a2m_options *o,
                    struct a2m_program *out, char *err, size_t err_size) {
    memset(out, 0, sizeof(*out));
    const struct pan_model *model = g77_model();
    if (!model) {
        snprintf(err, err_size, "no G77 in the model table");
        ralloc_free(s);
        return false;
    }
    const mesa_shader_stage stage = s->info.stage;
    s->options = pan_get_nir_shader_compiler_options(ARCH, stage, false);
    out->stage = stage;
    const uint32_t attributes = stage == MESA_SHADER_VERTEX ? attribute_mask(s) : 0;

    struct fetch fetch = {.raw = o->raw_targets};
    NIR_PASS(_, s, nir_shader_intrinsics_pass, lower_fetch, nir_metadata_control_flow, &fetch);
    out->reads_tile = fetch.used || o->blend;
    if (stage == MESA_SHADER_COMPUTE) {
        if (!s->info.shared_memory_explicit_layout)
            NIR_PASS(_, s, nir_lower_vars_to_explicit_types, nir_var_mem_shared,
                     glsl_get_natural_size_align_bytes);
        NIR_PASS(_, s, nir_lower_explicit_io, nir_var_mem_shared, nir_address_format_32bit_offset);
    } else {
        NIR_PASS(_, s, nir_lower_variable_initializers, nir_var_shader_out);
        NIR_PASS(_, s, nir_lower_io_vars_to_temporaries, nir_shader_get_entrypoint(s), nir_var_shader_out);
    }
    NIR_PASS(_, s, nir_lower_global_vars_to_local);
    NIR_PASS(_, s, nir_lower_var_copies);
    NIR_PASS(_, s, nir_lower_vars_to_ssa);
    NIR_PASS(_, s, nir_opt_copy_prop_vars);
    NIR_PASS(_, s, nir_opt_combine_stores, nir_var_all);
    NIR_PASS(_, s, nir_lower_system_values);
    const nir_lower_compute_system_values_options cs = {.shuffle_local_ids_for_quad_derivatives = true};
    NIR_PASS(_, s, nir_lower_compute_system_values, &cs);
    if (stage == MESA_SHADER_COMPUTE)
        NIR_PASS(_, s, nir_shader_intrinsics_pass, add_first_group, nir_metadata_control_flow, NULL);
    if (stage == MESA_SHADER_FRAGMENT && !o->samples4) {
        NIR_PASS(_, s, nir_shader_intrinsics_pass, one_sample, nir_metadata_control_flow, NULL);
        s->info.fs.uses_sample_shading = false;
    }
    if (stage == MESA_SHADER_FRAGMENT) NIR_PASS(_, s, nir_lower_wpos_center);
    pan_preprocess_nir(s, ARCH);

    if (stage != MESA_SHADER_COMPUTE) {
        io_locations(s, attributes);
        NIR_PASS(_, s, nir_lower_indirect_derefs_to_if_else_trees, nir_var_shader_in | nir_var_shader_out,
                 UINT32_MAX);
        NIR_PASS(_, s, nir_lower_io, nir_var_shader_in | nir_var_shader_out, slot_size,
                 nir_lower_io_use_interpolated_input_intrinsics);
        if (stage == MESA_SHADER_FRAGMENT)
            NIR_PASS(_, s, nir_shader_intrinsics_pass, lower_fixed_inputs, nir_metadata_control_flow, NULL);
        if (stage == MESA_SHADER_FRAGMENT && o->blend) NIR_PASS(_, s, nir_lower_blend, o->blend);
        if (stage == MESA_SHADER_FRAGMENT && o->samples4)
            NIR_PASS(_, s, nir_shader_intrinsics_pass, read_sample, nir_metadata_control_flow, NULL);
        NIR_PASS(_, s, nir_opt_copy_prop);
        NIR_PASS(_, s, nir_opt_constant_folding);
        NIR_PASS(_, s, nir_opt_dce);
        nir_shader_gather_info(s, nir_shader_get_entrypoint(s));
    }

    struct pan_compile_inputs in = {.arch = ARCH, .model = model, .is_blit = o->preload};
    struct pan_varying_layout own;
    if (stage == MESA_SHADER_VERTEX) {
        struct pan_varying_layout *l = varyings ? varyings : &own;
        pan_varying_collect_formats(l, s, ARCH, false);
        pan_build_varying_layout_compact(l, s, ARCH);
        in.varying_layout = l;
    } else if (stage == MESA_SHADER_FRAGMENT) {
        in.varying_layout = varyings;
    }
    NIR_PASS(_, s, nir_shader_instructions_pass, lower_resources, nir_metadata_control_flow, NULL);

    struct pan_shader_info info;
    pan_postprocess_nir(s, &in, &info);
    unsigned words = 0;
    NIR_PASS(_, s, nir_shader_intrinsics_pass, lower_sysvals, nir_metadata_control_flow, &words);
    out->sysval_words = ALIGN_POT(words, 2);
    /* leave a few for the compiler's own constants */
    enum { PUSH_LIMIT = 96 };
    struct push *push = calloc(1, sizeof(*push));
    push->buffers = o->push_buffers;
    unsigned next = out->sysval_words;
    if (o->push_buffers.mask[0] | o->push_buffers.mask[1] | o->push_buffers.mask[2])
        nir_shader_intrinsics_pass(s, push_collect, nir_metadata_all, push);
    for (unsigned buf = 0; buf < A2M_BUFFERS; buf++) {
        unsigned w;
        BITSET_FOREACH_SET(w, push->read[buf], PUSH_BUFFER_WORDS) {
            if (next >= PUSH_LIMIT) break;
            out->fau[next] = buf << 16 | 4 * w;
            out->fau_from_buffer[next / 32] |= 1u << (next % 32);
            push->at[buf][w] = ++next; /* + 1: 0 is "not pushed" */
        }
    }
    NIR_PASS(_, s, nir_shader_intrinsics_pass, push_rewrite, nir_metadata_control_flow, push);
    free(push);
    in.fau.reserved = ALIGN_POT(next, 2);
    in.fau.promote_immediates = true;
    if (o->final_nir) o->final_nir(o->ctx, s);
    struct util_dynarray bin = UTIL_DYNARRAY_INIT;
    pan_shader_compile(s, &in, &bin, &info);

    if (!bin.size) {
        /* legal: a shader without effect */
        out->size = 0;
    } else {
        out->code = malloc(bin.size);
        memcpy(out->code, bin.data, bin.size);
        out->size = bin.size;
    }
    util_dynarray_fini(&bin);
    out->work_regs = info.work_reg_count;
    out->tls_size = info.tls_size;
    out->wls_size = info.wls_size;
    out->preload = info.preload;
    out->fau_words = info.fau.count;
    out->needs_helpers = info.contains_barrier;
    if (stage == MESA_SHADER_VERTEX) out->triangles_offset = info.vs.no_psiz_offset;
    pan_fau_foreach_imm(&info.fau, i) out->fau[i] = info.fau.words[i].constant;
    if (stage == MESA_SHADER_FRAGMENT) {
        out->can_discard = info.fs.can_discard || info.fs.writes_coverage;
        out->late = (info.fs.writes_depth ? A2M_WRITES_DEPTH : 0) |
                    (info.fs.writes_stencil ? A2M_WRITES_STENCIL : 0) |
                    (info.writes_global && !info.fs.early_fragment_tests ? A2M_WRITES_MEMORY : 0) |
                    (info.fs.sample_shading ? A2M_PER_SAMPLE : 0);
    }
    if (stage == MESA_SHADER_VERTEX && info.vs.idvs && info.vs.secondary_enable) {
        out->secondary_offset = info.vs.secondary_offset;
        out->secondary_regs = info.vs.secondary_work_reg_count;
        out->secondary_preload = info.vs.secondary_preload;
    }
    const struct valhall_stats *v = &info.stats.valhall;
    out->instrs = v->instrs;
    out->cycles = v->cycles;
    out->spills = v->spills;
    out->fills = v->fills;
    snprintf(out->bound, sizeof(out->bound), "%s", unit_name(v));
    if (stage == MESA_SHADER_VERTEX && out->secondary_offset)
        out->instrs += info.stats_idvs_varying.valhall.instrs;
    ralloc_free(s);
    return true;
}

void a2m_program_finish(struct a2m_program *p) {
    free(p->code);
    memset(p, 0, sizeof(*p));
}

void a2m_disassemble(const struct a2m_program *p, FILE *f) {
    if (p->size) pan_disassemble(f, p->code, p->size, G77_ID, false);
}
