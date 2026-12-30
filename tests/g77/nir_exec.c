/* SPDX-License-Identifier: MIT */
#include "nir_exec.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "compiler/nir/nir.h"
#include "compiler/nir/nir_constant_expressions.h"
#include "compiler/nir/nir_serialize.h"
#include "panfrost/compiler/pan_compiler.h"
#include "panfrost/compiler/pan_nir.h"
#include "util/blob.h"
#include "util/half_float.h"
#include "util/format/u_format.h"
#include "util/texcompress_astc.h"
#include "util/ralloc.h"

__thread uint64_t nx_instructions;

struct nx_program {
    nir_shader *s;
    nir_function_impl *impl;
    uint32_t *at; /* ssa index -> first value */
    uint32_t values;
    nir_const_value *v; /* [value][lane] */
    bool reads_tile, discards, barrier, emits;
};

struct run {
    nir_const_value *v;
    struct nx_program *p;
    struct nx_env *e;
    uint32_t live;                       /* not demoted */
    uint32_t all;                        /* lanes that started */
    const nir_block *from[NX_LANES];     /* where each lane came from, for phis */
    uint32_t broke, continued;           /* lanes that left the innermost loop / its iteration */
    bool failed;
};

struct nx_program *nx_create(nir_shader *s) {
    struct nx_program *p = calloc(1, sizeof(*p));
    p->s = s;
    p->impl = nir_shader_get_entrypoint(s);
    nir_index_ssa_defs(p->impl);
    nir_metadata_require(p->impl, nir_metadata_block_index);
    p->at = calloc(p->impl->ssa_alloc + 1, sizeof(uint32_t));
    nir_foreach_block(b, p->impl) nir_foreach_instr(i, b) {
        nir_def *d = nir_instr_def(i);
        if (d) {
            p->at[d->index] = p->values;
            p->values += d->num_components;
        }
        if (i->type != nir_instr_type_intrinsic) continue;
        const nir_intrinsic_op op = nir_instr_as_intrinsic(i)->intrinsic;
        p->reads_tile |= op == nir_intrinsic_load_tile_pan || op == nir_intrinsic_load_tile_res_pan;
        p->barrier |= op == nir_intrinsic_barrier && nir_intrinsic_execution_scope(nir_instr_as_intrinsic(i)) == SCOPE_WORKGROUP;
        p->discards |= op == nir_intrinsic_demote || op == nir_intrinsic_terminate;
        p->emits |= op == nir_intrinsic_zs_emit_pan;
    }
    p->discards |= s->info.fs.uses_discard;
    p->v = calloc((size_t)p->values * NX_LANES + 1, sizeof(nir_const_value));
    return p;
}
struct nx_program *nx_load(const void *serialized, size_t bytes) {
    glsl_type_singleton_init_or_ref();
    struct blob_reader r;
    blob_reader_init(&r, serialized, bytes);
    nir_shader *s = nir_deserialize(NULL, pan_get_nir_shader_compiler_options(9, MESA_SHADER_FRAGMENT, false), &r);
    return s && !r.overrun ? nx_create(s) : NULL;
}
void nx_destroy(struct nx_program *p) {
    if (!p) return;
    ralloc_free(p->s);
    free(p->at);
    free(p->v);
    free(p);
}
bool nx_reads_tile(const struct nx_program *p) { return p->reads_tile; }
bool nx_discards(const struct nx_program *p) { return p->discards; }
bool nx_emits_depth(const struct nx_program *p) { return p->emits; }
bool nx_has_barrier(const struct nx_program *p) { return p->barrier; }
size_t nx_values(const struct nx_program *p) { return ((size_t)p->values * NX_LANES + 1) * sizeof(nir_const_value); }
const char *nx_name(const struct nx_program *p) { return p->s->info.name ? p->s->info.name : "?"; }

static inline nir_const_value *val(struct run *r, const nir_def *d, unsigned c, unsigned lane) {
    return &r->v[(r->p->at[d->index] + c) * NX_LANES + lane];
}
static inline uint32_t u32(struct run *r, nir_src s, unsigned c, unsigned lane) { return val(r, s.ssa, c, lane)->u32; }
static inline float f32(struct run *r, nir_src s, unsigned c, unsigned lane) { return val(r, s.ssa, c, lane)->f32; }

static void fail(struct run *r, const char *what, const char *name) {
    if (!r->failed && r->e->error && !r->e->error[0])
        snprintf(r->e->error, 256, "%s %s in %s", what, name, nx_name(r->p));
    r->failed = true;
}
#define FOR_LANES(m) for (uint32_t rest = (m), l; rest && ((l = (uint32_t)__builtin_ctz(rest)), 1); rest &= rest - 1)

static void alu(struct run *r, nir_alu_instr *a, uint32_t mask) {
    const nir_op_info *info = &nir_op_infos[a->op];
    const unsigned n = a->def.num_components;
    if (a->op == nir_op_mov || nir_op_is_vec(a->op)) {
        FOR_LANES(mask) {
            nir_const_value t[NIR_MAX_VEC_COMPONENTS];
            for (unsigned c = 0; c < n; c++)
                t[c] = a->op == nir_op_mov ? *val(r, a->src[0].src.ssa, a->src[0].swizzle[c], l)
                                           : *val(r, a->src[c].src.ssa, a->src[c].swizzle[0], l);
            for (unsigned c = 0; c < n; c++) *val(r, &a->def, c, l) = t[c];
        }
        return;
    }
    /* the frequent ones without the general evaluator */
    if (n == 1 && a->def.bit_size == 32 && (a->op == nir_op_fadd || a->op == nir_op_fmul || a->op == nir_op_iadd)) {
        const nir_const_value *x = val(r, a->src[0].src.ssa, a->src[0].swizzle[0], 0);
        const nir_const_value *y = val(r, a->src[1].src.ssa, a->src[1].swizzle[0], 0);
        nir_const_value *d = val(r, &a->def, 0, 0);
        FOR_LANES(mask) {
            nir_const_value t = {0};
            if (a->op == nir_op_fadd) t.f32 = x[l].f32 + y[l].f32;
            else if (a->op == nir_op_fmul) t.f32 = x[l].f32 * y[l].f32;
            else t.u32 = x[l].u32 + y[l].u32;
            d[l] = t;
        }
        return;
    }
    unsigned bits = a->def.bit_size;
    for (unsigned i = 0; i < info->num_inputs; i++)
        if (!nir_alu_type_get_type_size(info->input_types[i])) bits = a->src[i].src.ssa->bit_size;
    FOR_LANES(mask) {
        nir_const_value src[NIR_ALU_MAX_INPUTS][NIR_MAX_VEC_COMPONENTS], *ps[NIR_ALU_MAX_INPUTS], d[NIR_MAX_VEC_COMPONENTS];
        for (unsigned i = 0; i < info->num_inputs; i++) {
            const unsigned m = nir_ssa_alu_instr_src_components(a, i);
            for (unsigned c = 0; c < m; c++) src[i][c] = *val(r, a->src[i].src.ssa, a->src[i].swizzle[c], l);
            ps[i] = src[i];
        }
        uint16_t poison = 0;
        memset(d, 0, sizeof(d));
        nir_eval_const_opcode(a->op, d, &poison, n, bits, ps, r->p->s->info.float_controls_execution_mode);
        for (unsigned c = 0; c < n; c++) *val(r, &a->def, c, l) = d[c];
    }
}

static void put(struct run *r, nir_def *d, unsigned l, const uint32_t *w) {
    for (unsigned c = 0; c < d->num_components; c++) {
        nir_const_value v = {0};
        v.u32 = w[c];
        *val(r, d, c, l) = v;
    }
}

static void intrinsic(struct run *r, nir_intrinsic_instr *in, uint32_t mask) {
    struct nx_env *e = r->e;
    const uint32_t effects = mask & r->live;
    uint32_t w[4] = {0};
    const unsigned n = in->def.num_components;
    switch (in->intrinsic) {
    case nir_intrinsic_load_push_constant:
        FOR_LANES(mask) {
            const uint32_t at = u32(r, in->src[0], 0, l) + nir_intrinsic_base(in);
            if (at % 4 || at / 4 + n > e->fau_words) return fail(r, "constant outside of the FAU,", "load_push_constant");
            put(r, &in->def, l, e->fau + at / 4);
        }
        break;
    case nir_intrinsic_load_ubo:
        FOR_LANES(mask) {
            uint64_t va, size;
            if (!e->buffer(e->ctx, u32(r, in->src[0], 0, l), &va, &size)) return fail(r, "no buffer for", "load_ubo");
            const uint32_t at = u32(r, in->src[1], 0, l), bytes = in->def.bit_size / 8;
            for (unsigned c = 0; c < n; c++) {
                nir_const_value v = {0};
                const uint64_t a = (uint64_t)at + c * bytes;
                if (a + bytes <= size && !e->load(e->ctx, va + a, &v, bytes)) return fail(r, "page fault,", "load_ubo");
                *val(r, &in->def, c, l) = v;
            }
        }
        break;
    case nir_intrinsic_load_raw_vertex_id: case nir_intrinsic_load_vertex_id: FOR_LANES(mask) put(r, &in->def, l, &e->vertex[l]); break;
    case nir_intrinsic_load_instance_id: FOR_LANES(mask) put(r, &in->def, l, &e->instance[l]); break;
    case nir_intrinsic_load_shader_output_pan: FOR_LANES(mask) put(r, &in->def, l, &e->outputs); break;
    case nir_intrinsic_load_idvs_output_buf_index_pan: FOR_LANES(mask) put(r, &in->def, l, &e->packet[l]); break;
    case nir_intrinsic_load_attr_pan:
        FOR_LANES(mask) {
            const int got = e->attribute(e->ctx, u32(r, in->src[2], 0, l), u32(r, in->src[0], 0, l), u32(r, in->src[1], 0, l), w);
            if (!got) return fail(r, "fault,", "load_attr");
            for (int c = 0; got > 1 && c < 4 && nir_alu_type_get_base_type(nir_intrinsic_dest_type(in)) == nir_type_float; c++) {
                const float f = got == 3 ? (float)(int32_t)w[c] : (float)w[c];
                memcpy(&w[c], &f, 4);
            }
            put(r, &in->def, l, w);
        }
        break;
    case nir_intrinsic_lea_buf_pan: /* the packet of a vertex: high half marks it, the address counts from there */
        FOR_LANES(mask) {
            if (u32(r, in->src[0], 0, l) != 61u << 24) return fail(r, "unknown table for", "lea_buf");
            w[0] = 0;
            w[1] = 0x80000000u | u32(r, in->src[1], 0, l);
            put(r, &in->def, l, w);
        }
        break;
    case nir_intrinsic_store_global:
        FOR_LANES(effects) {
            const uint64_t a = val(r, in->src[1].ssa, 0, l)->u64;
            const unsigned bytes = nir_src_bit_size(in->src[0]) / 8, access = nir_intrinsic_access(in);
            for (unsigned c = 0; c < nir_src_num_components(in->src[0]); c++) {
                if (!(nir_intrinsic_write_mask(in) >> c & 1)) continue;
                const nir_const_value *v = val(r, in->src[0].ssa, c, l);
                const bool ok = access & (ACCESS_ISTREAM_PAN | ACCESS_ESTREAM_PAN)
                                    ? a >> 63 && e->vertex_out(e->ctx, access & ACCESS_ESTREAM_PAN, (uint32_t)(a >> 32) & 0x7fffffff,
                                                               (uint32_t)a + c * bytes, v, bytes)
                                    : e->store(e->ctx, a + c * bytes, v, bytes);
                if (!ok) return fail(r, "fault,", "store_global");
            }
        }
        break;
    case nir_intrinsic_store_global_psiz_pan:
        if (nir_src_bit_size(in->src[0]) != 16) return fail(r, "size of", "store_global_psiz");
        FOR_LANES(effects) if (e->point_size) e->point_size(e->ctx, e->packet[l], val(r, in->src[0].ssa, 0, l)->u16);
        break;
    case nir_intrinsic_load_global:
        FOR_LANES(mask) for (unsigned c = 0; c < n; c++) {
            nir_const_value v = {0};
            if (!e->load(e->ctx, val(r, in->src[0].ssa, 0, l)->u64 + c * in->def.bit_size / 8, &v, in->def.bit_size / 8))
                return fail(r, "page fault,", "load_global");
            *val(r, &in->def, c, l) = v;
        }
        break;
    case nir_intrinsic_load_var_buf_flat_pan:
        if (in->def.bit_size != 32) return fail(r, "size of", "load_var_buf_flat");
        FOR_LANES(mask) {
            if (!e->varying(e->ctx, u32(r, in->src[0], 0, l), l, n, true, 0, 0, w)) return fail(r, "fault,", "load_var_buf_flat");
            put(r, &in->def, l, w);
        }
        break;
    case nir_intrinsic_load_var_buf_pan:
        if (in->def.bit_size != 32 || nir_src_bit_size(in->src[0]) != 32) return fail(r, "size of", "load_var_buf");
        FOR_LANES(mask) {
            float f[4] = {0};
            if (!e->varying(e->ctx, u32(r, in->src[0], 0, l), l, n, false, nir_intrinsic_flags(in) & 3, u32(r, in->src[1], 0, l), f)) return fail(r, "fault,", "load_var_buf");
            memcpy(w, f, sizeof(w));
            put(r, &in->def, l, w);
        }
        break;
    case nir_intrinsic_load_var_special_pan: {
        const unsigned name = nir_intrinsic_flags(in) & 3, place = nir_intrinsic_flags(in) >> 2 & 3;
        if (name == PAN_VARYING_NAME_POINT) {
            FOR_LANES(mask) { float f[2]; e->point(e->ctx, l, f); memcpy(w, f, sizeof(f)); put(r, &in->def, l, w); }
            break;
        }
        if (name != PAN_VARYING_NAME_FRAG_Z && name != PAN_VARYING_NAME_FRAG_W)
            return fail(r, "unknown", "load_var_special");
        FOR_LANES(mask) { float f; e->special(e->ctx, l, name == PAN_VARYING_NAME_FRAG_W, place, u32(r, in->src[0], 0, l), &f); put(r, &in->def, l, (uint32_t *)&f); }
        break;
    }
    case nir_intrinsic_load_pixel_coord:
        FOR_LANES(mask) {
            nir_const_value v = {0};
            v.u16 = (uint16_t)e->pixel_x[l];
            *val(r, &in->def, 0, l) = v;
            v.u16 = (uint16_t)e->pixel_y[l];
            *val(r, &in->def, 1, l) = v;
        }
        break;
    case nir_intrinsic_load_front_face:
        FOR_LANES(mask) { nir_const_value v = {0}; v.b = e->front; *val(r, &in->def, 0, l) = v; }
        break;
    case nir_intrinsic_ddx: case nir_intrinsic_ddx_fine: case nir_intrinsic_ddx_coarse:
    case nir_intrinsic_ddy: case nir_intrinsic_ddy_fine: case nir_intrinsic_ddy_coarse: {
        const unsigned bit = in->intrinsic == nir_intrinsic_ddx || in->intrinsic == nir_intrinsic_ddx_fine ||
                                     in->intrinsic == nir_intrinsic_ddx_coarse ? 1 : 2;
        FOR_LANES(mask) for (unsigned c = 0; c < n; c++) {
            const float d = f32(r, in->src[0], c, l | bit) - f32(r, in->src[0], c, l & ~bit);
            nir_const_value v = {0};
            v.f32 = d;
            *val(r, &in->def, c, l) = v;
        }
        break;
    }
    case nir_intrinsic_load_cumulative_coverage_pan: case nir_intrinsic_load_sample_mask:
        FOR_LANES(mask) { w[0] = r->live >> l & 1 ? e->cover[l] : 0; put(r, &in->def, l, w); }
        break;
    case nir_intrinsic_load_sample_mask_in: FOR_LANES(mask) put(r, &in->def, l, &e->raster[l]); break;
    case nir_intrinsic_load_sample_id: FOR_LANES(mask) put(r, &in->def, l, &e->sample); break;
    case nir_intrinsic_load_sample_centroid_pan: FOR_LANES(mask) { w[0] = 0; put(r, &in->def, l, w); } break;
    case nir_intrinsic_cubeface_pan: FOR_LANES(mask) {
        const float v[3] = {f32(r, in->src[0], 0, l), f32(r, in->src[1], 0, l), f32(r, in->src[2], 0, l)}, a[3] = {fabsf(v[0]), fabsf(v[1]), fabsf(v[2])};
        const unsigned i = a[0] >= a[1] && a[0] >= a[2] ? 0 : a[1] >= a[2] ? 1 : 2;
        memcpy(w, &a[i], 4), w[1] = (2 * i + signbit(v[i])) << 29;
        put(r, &in->def, l, w);
    } break;
    case nir_intrinsic_cube_ssel_pan: case nir_intrinsic_cube_tsel_pan: FOR_LANES(mask) { /* z x face; y z face */
        const float a = f32(r, in->src[0], 0, l), b = f32(r, in->src[1], 0, l);
        const unsigned face = u32(r, in->src[2], 0, l) >> 29;
        const float s[6] = {-a, a, b, b, b, -b}, t[6] = {-a, -a, b, -b, -a, -a};
        memcpy(w, in->intrinsic == nir_intrinsic_cube_ssel_pan ? &s[face] : &t[face], 4);
        put(r, &in->def, l, w);
    } break;
    case nir_intrinsic_atest_pan:
        FOR_LANES(mask) {
            w[0] = u32(r, in->src[0], 0, l);
            if (w[0] && effects >> l & 1 && e->atest) w[0] = e->atest(e->ctx, l, w[0], nir_src_bit_size(in->src[1]) == 32 ? f32(r, in->src[1], 0, l) : _mesa_half_to_float(val(r, in->src[1].ssa, 0, l)->u16));
            put(r, &in->def, l, w);
        }
        break;
    case nir_intrinsic_zs_emit_pan: {
        const unsigned flags = nir_intrinsic_flags(in);
        FOR_LANES(mask) {
            const float z = flags & BITFIELD_BIT(FRAG_RESULT_DEPTH) ? f32(r, in->src[1], 0, l) : 0;
            const uint32_t s = flags & BITFIELD_BIT(FRAG_RESULT_STENCIL) ? u32(r, in->src[2], 0, l) : 0;
            if (!e->emit) return fail(r, "no place for", "zs_emit");
            w[0] = u32(r, in->src[0], 0, l);
            if (w[0] && effects >> l & 1)
                w[0] = e->emit(e->ctx, l, w[0], flags & BITFIELD_BIT(FRAG_RESULT_DEPTH) ? &z : NULL,
                               flags & BITFIELD_BIT(FRAG_RESULT_STENCIL) ? &s : NULL);
            put(r, &in->def, l, w);
        }
        break;
    }
    case nir_intrinsic_demote: case nir_intrinsic_terminate: r->live &= ~mask; break;
    case nir_intrinsic_demote_if: case nir_intrinsic_terminate_if:
        FOR_LANES(mask) if (val(r, in->src[0].ssa, 0, l)->b) r->live &= ~(1u << l);
        break;
    case nir_intrinsic_load_blend_descriptor_pan:
        FOR_LANES(mask) { nir_const_value v = {0}; v.u64 = e->blend_descriptor(e->ctx, nir_intrinsic_base(in)); *val(r, &in->def, 0, l) = v; }
        break;
    case nir_intrinsic_load_tile_pan: case nir_intrinsic_load_tile_res_pan:
        FOR_LANES(mask) {
            const uint32_t place = u32(r, in->src[0], 0, l);
            if (!e->tile_load(e->ctx, l, place >> 8 & 0xff, place & 0xff, u32(r, in->src[2], 0, l),
                              nir_alu_type_get_base_type(nir_intrinsic_dest_type(in)) != nir_type_float, w))
                return fail(r, "fault,", "load_tile");
            put(r, &in->def, l, w);
        }
        break;
    case nir_intrinsic_blend_pan:
        FOR_LANES(effects) {
            for (unsigned c = 0; c < 4; c++) w[c] = c < nir_src_num_components(in->src[2]) ? u32(r, in->src[2], c, l) : 0;
            if (nir_src_bit_size(in->src[2]) != 32) return fail(r, "16-bit", "blend");
            const uint32_t cover = u32(r, in->src[0], 0, l);
            if (!cover) continue;
            const nir_alu_type t = nir_alu_type_get_base_type(nir_intrinsic_src_type(in));
            if (!e->blend(e->ctx, l, nir_intrinsic_io_semantics(in).location - FRAG_RESULT_DATA0,
                          val(r, in->src[1].ssa, 0, l)->u64, cover, t != nir_type_float, w))
                return fail(r, "fault,", "blend");
        }
        break;
    case nir_intrinsic_ballot: case nir_intrinsic_ballot_relaxed: {
        uint32_t yes = 0;
        FOR_LANES(mask) if (u32(r, in->src[0], 0, l)) yes |= 1u << l;
        FOR_LANES(mask) put(r, &in->def, l, &yes);
        break;
    }
    case nir_intrinsic_clper_pan: case nir_intrinsic_clper_xor_pan: case nir_intrinsic_clper_accum_pan:
    case nir_intrinsic_clper_shift_pan: case nir_intrinsic_clper_rotate_pan: {
        uint32_t got[NX_LANES];
        FOR_LANES(mask) {
            uint32_t from = val(r, in->src[1].ssa, 0, l)->u8;
            if (in->intrinsic == nir_intrinsic_clper_xor_pan) from ^= l;
            else if (in->intrinsic == nir_intrinsic_clper_accum_pan) from = (l ^ from) & (from - 1);
            else if (in->intrinsic == nir_intrinsic_clper_shift_pan) from = (l + from) & 255;
            else if (in->intrinsic == nir_intrinsic_clper_rotate_pan) from = (l + from) % 16;
            got[l] = from < NX_LANES && mask >> from & 1 ? u32(r, in->src[0], 0, from) : u32(r, in->src[2], 0, l);
        }
        FOR_LANES(mask) put(r, &in->def, l, &got[l]);
        break;
    }
    case nir_intrinsic_load_local_invocation_id: FOR_LANES(mask) put(r, &in->def, l, e->local[l]); break;
    case nir_intrinsic_load_global_invocation_id: FOR_LANES(mask) put(r, &in->def, l, e->global[l]); break;
    case nir_intrinsic_load_workgroup_id: FOR_LANES(mask) put(r, &in->def, l, e->group); break;
    case nir_intrinsic_load_subgroup_invocation: FOR_LANES(mask) put(r, &in->def, l, &e->subgroup[l]); break;
    case nir_intrinsic_load_shared_base_ptr:
        FOR_LANES(mask) { nir_const_value v = {0}; v.u64 = e->shared; *val(r, &in->def, 0, l) = v; }
        break;
    case nir_intrinsic_barrier:
        if (nir_intrinsic_execution_scope(in) == SCOPE_WORKGROUP) {
            if (mask != r->all) return fail(r, "not all invocations reach the", "barrier");
            e->barrier(e->ctx);
        }
        break;
    case nir_intrinsic_load_ssbo_address: /* a reference to a buffer is (offset, handle) */
        FOR_LANES(mask) {
            uint64_t va, size;
            if (!e->buffer(e->ctx, u32(r, in->src[0], 0, l), &va, &size)) return fail(r, "no buffer for", "load_ssbo_address");
            nir_const_value v = {0};
            v.u64 = u32(r, in->src[1], 0, l) < size ? va + u32(r, in->src[1], 0, l) : 0;
            *val(r, &in->def, 0, l) = v;
        }
        break;
    case nir_intrinsic_load_ssbo:
        FOR_LANES(mask) {
            uint64_t va, size;
            if (!e->buffer(e->ctx, u32(r, in->src[0], 0, l), &va, &size)) return fail(r, "no buffer for", "load_ssbo");
            const uint32_t at = u32(r, in->src[1], 0, l), bytes = in->def.bit_size / 8;
            for (unsigned c = 0; c < n; c++) {
                nir_const_value v = {0};
                const uint64_t a = (uint64_t)at + c * bytes;
                if (a + bytes <= size && !e->load(e->ctx, va + a, &v, bytes)) return fail(r, "page fault,", "load_ssbo");
                *val(r, &in->def, c, l) = v;
            }
        }
        break;
    case nir_intrinsic_load_shared:
        FOR_LANES(mask) for (unsigned c = 0; c < n; c++) {
            nir_const_value v = {0};
            const uint32_t at = nir_intrinsic_base(in) + u32(r, in->src[0], 0, l) + c * in->def.bit_size / 8;
            if (at + in->def.bit_size / 8 > e->shared_bytes) return fail(r, "outside of the threadgroup's memory,", "load_shared");
            if (!e->load(e->ctx, e->shared + at, &v, in->def.bit_size / 8)) return fail(r, "page fault,", "load_shared");
            *val(r, &in->def, c, l) = v;
        }
        break;
    case nir_intrinsic_store_shared:
        FOR_LANES(effects) for (unsigned c = 0; c < nir_src_num_components(in->src[0]); c++) {
            const unsigned bytes = nir_src_bit_size(in->src[0]) / 8;
            if (!(nir_intrinsic_write_mask(in) >> c & 1)) continue;
            const uint32_t at = nir_intrinsic_base(in) + u32(r, in->src[1], 0, l) + c * bytes;
            if (at + bytes > e->shared_bytes) return fail(r, "outside of the threadgroup's memory,", "store_shared");
            if (!e->store(e->ctx, e->shared + at, val(r, in->src[0].ssa, c, l), bytes)) return fail(r, "page fault,", "store_shared");
        }
        break;
    case nir_intrinsic_global_atomic: case nir_intrinsic_global_atomic_swap:
    case nir_intrinsic_shared_atomic: case nir_intrinsic_shared_atomic_swap:
    {
        static pthread_mutex_t one = PTHREAD_MUTEX_INITIALIZER; /* groups run on several threads */
        pthread_mutex_lock(&one);
        FOR_LANES(effects) {
            const bool shared = in->intrinsic == nir_intrinsic_shared_atomic || in->intrinsic == nir_intrinsic_shared_atomic_swap;
            const uint64_t a = shared ? e->shared + nir_intrinsic_base(in) + u32(r, in->src[0], 0, l) : val(r, in->src[0].ssa, 0, l)->u64;
            uint32_t old;
            if (in->def.bit_size != 32) { fail(r, "size of", "atomic"); break; }
            if (!e->load(e->ctx, a, &old, 4)) { fail(r, "page fault,", "atomic"); break; }
            const uint32_t x = u32(r, in->src[1], 0, l);
            uint32_t v;
            switch (nir_intrinsic_atomic_op(in)) {
            case nir_atomic_op_iadd: v = old + x; break;
            case nir_atomic_op_imin: v = (int32_t)x < (int32_t)old ? x : old; break;
            case nir_atomic_op_umin: v = x < old ? x : old; break;
            case nir_atomic_op_imax: v = (int32_t)x > (int32_t)old ? x : old; break;
            case nir_atomic_op_umax: v = x > old ? x : old; break;
            case nir_atomic_op_iand: v = old & x; break;
            case nir_atomic_op_ior: v = old | x; break;
            case nir_atomic_op_ixor: v = old ^ x; break;
            case nir_atomic_op_xchg: v = x; break;
            case nir_atomic_op_fadd: { float p, q; memcpy(&p, &old, 4), memcpy(&q, &x, 4); p += q; memcpy(&v, &p, 4); break; }
            case nir_atomic_op_cmpxchg: v = old == x ? u32(r, in->src[2], 0, l) : old; break;
            default: v = old; fail(r, "unknown", "atomic");
            }
            if (!e->store(e->ctx, a, &v, 4)) { fail(r, "page fault,", "atomic"); break; }
            put(r, &in->def, l, &old);
        }
        pthread_mutex_unlock(&one);
        break;
    }
    default:
        fail(r, "unknown intrinsic", nir_intrinsic_infos[in->intrinsic].name);
    }
}

static void texture(struct run *r, nir_tex_instr *t, uint32_t mask) {
    const int th = nir_tex_instr_src_index(t, nir_tex_src_texture_handle);
    const bool wide = t->backend_flags & 1; /* two full handles; otherwise both in one word */
    int at = nir_tex_instr_src_index(t, nir_tex_src_backend1);
    if (at < 0) at = nir_tex_instr_src_index(t, nir_tex_src_coord);
    if (th < 0 || at < 0 || (t->sampler_dim != GLSL_SAMPLER_DIM_2D && t->sampler_dim != GLSL_SAMPLER_DIM_RECT && t->sampler_dim != GLSL_SAMPLER_DIM_CUBE) || (t->is_array && t->sampler_dim == GLSL_SAMPLER_DIM_CUBE) || t->is_shadow ||
        (t->op != nir_texop_tex && t->op != nir_texop_txl && t->op != nir_texop_txf && t->op != nir_texop_txb &&
         t->op != nir_texop_txd && t->op != nir_texop_gradient_pan) ||
        (t->backend_flags & (t->op == nir_texop_txf ? 0x8 : 0xc)) /* offsets, comparisons */ || (t->backend_flags >> 1 & 1) != t->is_array)
    {
        static char what[96];
        snprintf(what, sizeof(what), "texture operation %d, dimension %d%s%s, flags %#x, sources %d %d", t->op, t->sampler_dim,
                 t->is_array ? " array" : "", t->is_shadow ? " shadow" : "", t->backend_flags, th, at);
        return fail(r, "unknown", what);
    }
    float all[NX_LANES][2]; /* a quad's, for its derivatives */
    for (unsigned l = 0; l < NX_LANES; l++)
        for (unsigned c = 0; c < 2; c++) all[l][c] = f32(r, t->src[at].src, c, l);
    FOR_LANES(mask) {
        const float *uv = all[l];
        const int32_t xy[2] = {(int32_t)u32(r, t->src[at].src, 0, l), (int32_t)u32(r, t->src[at].src, 1, l)};
        uint32_t w[4], h = u32(r, t->src[th].src, 0, l), sampler = u32(r, t->src[th].src, 1, l);
        if (!wide) sampler = (h >> 11 & 31) << 24 | (h & 1023), h = h >> 27 << 24 | (h >> 16 & 1023);
        if (t->op == nir_texop_gradient_pan) { /* a level in 1/256 from du/dx, du/dy, dv/dx, dv/dy, for txd; or from the quad */
            uint32_t size[2], g[4] = {0, 0, 0, 0};
            if (!r->e->texture_size(r->e->ctx, h, size)) return fail(r, "fault,", "texture");
            float d[4];
            if (t->backend_flags & 1 << 7) for (unsigned c = 0; c < 4; c++) d[c] = f32(r, t->src[at].src, c, l);
            else {
                const float (*q)[2] = (const float (*)[2])all + (l & ~3u);
                for (unsigned c = 0; c < 2; c++) d[2 * c] = q[1][c] - q[0][c], d[2 * c + 1] = q[2][c] - q[0][c];
            }
            float x, y;
            if (t->sampler_dim == GLSL_SAMPLER_DIM_CUBE) { /* the direction's, x and y in turn; the rest is in the second word: not modelled */
                return fail(r, "unknown", "gradient on a cube");
            }
            for (unsigned c = 0; c < 4; c++) d[c] *= (float)size[c / 2];
            x = d[0] * d[0] + d[2] * d[2], y = d[1] * d[1] + d[3] * d[3];
            const float level = 0.5f * log2f(x > y ? x : y) * 256;
            g[0] = (uint16_t)(int16_t)(level > 32767 ? 32767 : level > -32768 ? level : -32768);
            put(r, &t->def, l, g);
            continue;
        }
        const unsigned lod_mode = t->backend_flags >> 4 & 7; /* BI_VA_LOD_MODE_* */
        /* behind the coordinates and the picture of an array: the level or what is added to it, in 1/256 */
        const float lod = t->op == nir_texop_txf && t->backend_flags & 4 ? (float)(u32(r, t->src[at].src, t->is_array ? 3 : 2, l) >> 24)
                          : t->op == nir_texop_txf ? (float)(wide ? 0 : u32(r, t->src[th].src, 1, l) >> 12 & 15)
                          : (t->op == nir_texop_txb || t->op == nir_texop_txl || t->op == nir_texop_txd) && nir_src_num_components(t->src[at].src) > 2 + t->is_array
                              ? (int16_t)u32(r, t->src[at].src, 2 + t->is_array, l) / 256.0f : 0;
        /* a sampled array's picture comes as a float, as Mesa hands it over */
        const float picture = t->is_array && t->op != nir_texop_txf ? f32(r, t->src[at].src, 2, l) : 0;
        const uint32_t layer = !t->is_array ? 0 : t->op == nir_texop_txf ? u32(r, t->src[at].src, 2, l) : picture > 0 ? (uint32_t)rintf(fminf(picture, 65535)) : 0;
        if (!r->e->texture(r->e->ctx, l & 3, h, sampler, t->op == nir_texop_txf, lod_mode == 1 || lod_mode == 3, lod, uv, xy, layer, w))
            return fail(r, "fault,", "texture");
        put(r, &t->def, l, w);
    }
}

static void block(struct run *r, nir_block *b, uint32_t *mask) {
    /* phis read before any is written */
    nir_const_value old[64][NX_LANES];
    unsigned n = 0;
    nir_foreach_phi(phi, b) {
        FOR_LANES(*mask) nir_foreach_phi_src(s, phi) if (s->pred == r->from[l])
            for (unsigned c = 0; c < phi->def.num_components && n + c < 64; c++) old[n + c][l] = *val(r, s->src.ssa, c, l);
        n += phi->def.num_components;
        if (n > 64) return fail(r, "too many", "phis");
    }
    n = 0;
    nir_foreach_phi(phi, b) {
        FOR_LANES(*mask) for (unsigned c = 0; c < phi->def.num_components; c++) *val(r, &phi->def, c, l) = old[n + c][l];
        n += phi->def.num_components;
    }
    nir_foreach_instr(i, b) {
        if (r->failed || !*mask) break;
        nx_instructions++;
        switch (i->type) {
        case nir_instr_type_alu: alu(r, nir_instr_as_alu(i), *mask); break;
        case nir_instr_type_intrinsic: intrinsic(r, nir_instr_as_intrinsic(i), *mask); break;
        case nir_instr_type_tex: texture(r, nir_instr_as_tex(i), *mask); break;
        case nir_instr_type_load_const: {
            nir_load_const_instr *k = nir_instr_as_load_const(i);
            FOR_LANES(*mask) for (unsigned c = 0; c < k->def.num_components; c++) *val(r, &k->def, c, l) = k->value[c];
            break;
        }
        case nir_instr_type_undef: {
            nir_def *d = nir_instr_def(i);
            FOR_LANES(*mask) for (unsigned c = 0; c < d->num_components; c++) val(r, d, c, l)->u64 = 0;
            break;
        }
        case nir_instr_type_phi: break;
        case nir_instr_type_jump:
            if (nir_instr_as_jump(i)->type == nir_jump_break) r->broke |= *mask;
            else if (nir_instr_as_jump(i)->type == nir_jump_continue) r->continued |= *mask;
            else return fail(r, "unknown", "jump");
            FOR_LANES(*mask) r->from[l] = b;
            *mask = 0;
            return;
        default: return fail(r, "unknown", "instruction");
        }
    }
    FOR_LANES(*mask) r->from[l] = b;
}

/* returns the lanes that reach the end */
static uint32_t list(struct run *r, struct exec_list *cf, uint32_t mask) {
    foreach_list_typed(nir_cf_node, node, node, cf) {
        if (r->failed || !mask) break;
        switch (node->type) {
        case nir_cf_node_block: block(r, nir_cf_node_as_block(node), &mask); break;
        case nir_cf_node_if: {
            nir_if *i = nir_cf_node_as_if(node);
            uint32_t yes = 0;
            FOR_LANES(mask) if (val(r, i->condition.ssa, 0, l)->b) yes |= 1u << l;
            const uint32_t no = mask & ~yes;
            mask = (yes ? list(r, &i->then_list, yes) : 0) | (no ? list(r, &i->else_list, no) : 0);
            break;
        }
        case nir_cf_node_loop: {
            const uint32_t broke = r->broke, continued = r->continued;
            r->broke = 0;
            unsigned turns = 0;
            while (mask && !r->failed) {
                r->continued = 0;
                mask = list(r, &nir_cf_node_as_loop(node)->body, mask) | r->continued;
                if (++turns > 100000) fail(r, "endless", "loop");
            }
            mask = r->broke;
            r->broke = broke;
            r->continued = continued;
            break;
        }
        default: fail(r, "unknown", "control flow");
        }
    }
    return mask;
}

bool nx_run(struct nx_program *p, struct nx_env *e, uint32_t live) {
    struct run r = {.v = e->values ? e->values : p->v, .p = p, .e = e, .live = live};
    r.all = p->s->info.stage == MESA_SHADER_FRAGMENT ? (1u << NX_QUAD) - 1 : live;
    list(&r, &p->impl->body, r.all);
    return !r.failed;
}

void nx_astc8(const uint8_t block[16], bool srgb, uint8_t pixels[256]) {
    _mesa_unpack_astc_2d_ldr(pixels, 32, block, 16, 8, 8, srgb ? PIPE_FORMAT_ASTC_8x8_SRGB : PIPE_FORMAT_ASTC_8x8);
}

bool nx_bc(uint32_t which, const uint8_t *block, unsigned x, unsigned y, float rgba[4]) {
    static const enum pipe_format formats[] = {PIPE_FORMAT_DXT1_RGBA, PIPE_FORMAT_DXT3_RGBA, PIPE_FORMAT_DXT5_RGBA, PIPE_FORMAT_RGTC1_UNORM,
        PIPE_FORMAT_RGTC1_SNORM, PIPE_FORMAT_RGTC2_UNORM, PIPE_FORMAT_RGTC2_SNORM, PIPE_FORMAT_BPTC_RGB_UFLOAT, PIPE_FORMAT_BPTC_RGB_FLOAT, PIPE_FORMAT_BPTC_RGBA_UNORM};
    if (which < 48 || which - 48 >= sizeof(formats) / sizeof(formats[0])) return false;
    util_format_fetch_rgba_func(formats[which - 48])(rgba, block, x, y);
    return true;
}
