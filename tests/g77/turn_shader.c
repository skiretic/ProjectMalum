/* SPDX-License-Identifier: MIT */
/* turn_shader: writes drivers/experimental/mt6893/mt6893_turn_shader.h, the machine code of the kernel that turns WindowServer's landscape picture onto the
 * upright panel (drivers/experimental/mt6893/mt6893_turn.hpp). The kext has no shader compiler, so the code is kept in the repository; build.sh turn makes
 * it again and compares.
 *   turn_shader FILE
 * 16 threads do 4x4 pixels, and a task is a band of 16 rows of the picture: it reads and writes few cache lines at a time, and the cores
 * share the bands. Pixels past the edge repeat the last one.
 * A third program, "burn", is no part of the display: it is the load for the clock's test (drivers/experimental/mt6893/mt6893_gpu_clock.cpp). One wrong bit
 * in any of its rounds changes the thread's result, and the results are known: burn_thread() is the same on the CPU. */
#include <math.h>
#include "air2mali.h"
#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"
#include "compiler/nir/nir_serialize.h"

enum { WIDTH = 1334, HEIGHT = 750 }; /* mt6893_display_proto.hpp */
enum { SOURCE, SOURCE_PITCH, PANEL, PANEL_PITCH, PARAMETERS };

static nir_def *parameter(nir_builder *b, unsigned i) {
    return nir_load_ubo(b, 1, 32, nir_imm_int(b, 0), nir_imm_int(b, 4 * i), .align_mul = 4, .range = 4 * PARAMETERS);
}
static nir_shader *shader(bool half) {
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, NULL, half ? "turn_half" : "turn_bytes");
    b.shader->info.workgroup_size[0] = 16;
    b.shader->info.workgroup_size[1] = b.shader->info.workgroup_size[2] = 1;
    b.shader->info.num_ubos = 1;
    nir_def *group = nir_load_workgroup_id(&b), *thread = nir_channel(&b, nir_load_local_invocation_id(&b), 0);
    nir_def *x = nir_iadd(&b, nir_imul_imm(&b, nir_channel(&b, group, 0), 4), nir_iand_imm(&b, thread, 3));
    nir_def *y = nir_iadd(&b, nir_iadd(&b, nir_imul_imm(&b, nir_channel(&b, group, 2), 16), nir_imul_imm(&b, nir_channel(&b, group, 1), 4)),
                          nir_ushr_imm(&b, thread, 2));
    x = nir_umin(&b, x, nir_imm_int(&b, WIDTH - 1));
    y = nir_umin(&b, y, nir_imm_int(&b, HEIGHT - 1));
    nir_def *from = nir_iadd(&b, nir_iadd(&b, parameter(&b, SOURCE), nir_imul(&b, y, parameter(&b, SOURCE_PITCH))),
                             nir_imul_imm(&b, x, half ? 8 : 4));
    nir_def *to = nir_iadd(&b, nir_iadd(&b, parameter(&b, PANEL), nir_imul(&b, x, parameter(&b, PANEL_PITCH))),
                           nir_imul_imm(&b, nir_isub(&b, nir_imm_int(&b, HEIGHT - 1), y), 4));
    nir_def *pixel;
    if (half) {
        /* the display driver's HalfTable: clamped to 0..1, and rounded to the nearest of 255 */
        nir_def *p = nir_f2f32(&b, nir_load_global(&b, 4, 16, nir_u2u64(&b, from), .align_mul = 8));
        p = nir_f2u32(&b, nir_fadd_imm(&b, nir_fmul_imm(&b, nir_fsat(&b, p), 255), 0.5));
        pixel = nir_ior(&b, nir_ior(&b, nir_ishl_imm(&b, nir_channel(&b, p, 0), 16), nir_ishl_imm(&b, nir_channel(&b, p, 1), 8)),
                        nir_channel(&b, p, 2));
    } else {
        pixel = nir_load_global(&b, 1, 32, nir_u2u64(&b, from), .align_mul = 4);
    }
    nir_store_global(&b, nir_ior_imm(&b, pixel, 0xff000000), nir_u2u64(&b, to), .align_mul = 4);
    return b.shader;
}

enum { BURN_OUT, BURN_ROUNDS_AT, BURN_PARAMETERS };
/* Groups of 16 threads; the few layers are for the software GPU. A whole layer of X and Y is one task for the hardware: a layer of 4096
 * groups, 65536 threads, ended at once with "data invalid" (status 0x58) on the device. The picture's layers have 334 x 4 groups. */
enum { BURN_ROUNDS = 400, BURN_X = 32, BURN_Y = 4, BURN_LAYERS = 32, BURN_FEW_LAYERS = 2 };
static uint32_t bits(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static uint32_t burn_thread(uint32_t id) {
    uint32_t u = id * 2654435761u + 1;
    float f[4];
    for (int k = 0; k < 4; k++) f[k] = (float)((id * 4 + k) & 0xffff) * 0x1p-16f;
    for (int i = 0; i < BURN_ROUNDS; i++) {
        for (int k = 0; k < 4; k++) {
            f[k] = fmaf(f[k], 3.0f, 0.1f);
            f[k] = f[k] - floorf(f[k]);
        }
        u = u * 1664525u + 1013904223u;
        u ^= u >> 13;
        u ^= bits(f[0]) + bits(f[1]);
        u += bits(f[2]) ^ bits(f[3]);
    }
    return u;
}
static uint32_t burn_sum(uint32_t layers) {
    uint32_t sum = 2166136261u;
    for (uint32_t id = 0; id < layers * BURN_X * BURN_Y * 16; id++) sum = (sum ^ burn_thread(id)) * 16777619u;
    return sum;
}
static nir_shader *burn(void) {
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, NULL, "burn");
    b.shader->info.workgroup_size[0] = 16;
    b.shader->info.workgroup_size[1] = b.shader->info.workgroup_size[2] = 1;
    b.shader->info.num_ubos = 1;
    b.fp_math_ctrl = nir_fp_no_fast_math; /* as the CPU does it */
    const struct glsl_type *uint = glsl_uint_type(), *vec = glsl_vec4_type();
    nir_variable *vu = nir_local_variable_create(b.impl, uint, "u"), *vf = nir_local_variable_create(b.impl, vec, "f"),
                 *vi = nir_local_variable_create(b.impl, uint, "i");
    nir_def *group = nir_load_workgroup_id(&b), *id = nir_channel(&b, group, 2);
    id = nir_iadd(&b, nir_imul_imm(&b, id, BURN_Y), nir_channel(&b, group, 1));
    id = nir_iadd(&b, nir_imul_imm(&b, id, BURN_X), nir_channel(&b, group, 0));
    id = nir_iadd(&b, nir_imul_imm(&b, id, 16), nir_channel(&b, nir_load_local_invocation_id(&b), 0));
    nir_def *first = nir_imul_imm(&b, id, 4);
    nir_def *start = nir_iand_imm(&b, nir_vec4(&b, first, nir_iadd_imm(&b, first, 1), nir_iadd_imm(&b, first, 2), nir_iadd_imm(&b, first, 3)), 0xffff);
    nir_store_var(&b, vf, nir_fmul_imm(&b, nir_u2f32(&b, start), 0x1p-16), 15);
    nir_store_var(&b, vu, nir_iadd_imm(&b, nir_imul(&b, id, nir_imm_int(&b, (int)2654435761u)), 1), 1);
    nir_store_var(&b, vi, nir_imm_int(&b, 0), 1);
    nir_push_loop(&b);
    {
        nir_def *i = nir_load_var(&b, vi);
        nir_break_if(&b, nir_uge(&b, i, parameter(&b, BURN_ROUNDS_AT)));
        nir_def *f = nir_ffma(&b, nir_load_var(&b, vf), nir_imm_vec4(&b, 3, 3, 3, 3), nir_imm_vec4(&b, 0.1f, 0.1f, 0.1f, 0.1f));
        f = nir_fsub(&b, f, nir_ffloor(&b, f));
        nir_store_var(&b, vf, f, 15);
        nir_def *u = nir_iadd_imm(&b, nir_imul_imm(&b, nir_load_var(&b, vu), 1664525), 1013904223);
        u = nir_ixor(&b, u, nir_ushr_imm(&b, u, 13));
        u = nir_ixor(&b, u, nir_iadd(&b, nir_channel(&b, f, 0), nir_channel(&b, f, 1)));
        u = nir_iadd(&b, u, nir_ixor(&b, nir_channel(&b, f, 2), nir_channel(&b, f, 3)));
        nir_store_var(&b, vu, u, 1);
        nir_store_var(&b, vi, nir_iadd_imm(&b, i, 1), 1);
    }
    nir_pop_loop(&b, NULL);
    nir_store_global(&b, nir_load_var(&b, vu), nir_u2u64(&b, nir_iadd(&b, parameter(&b, BURN_OUT), first)), .align_mul = 4);
    nir_lower_vars_to_ssa(b.shader);
    return b.shader;
}

static void keep(void *blob, nir_shader *s) { nir_serialize(blob, s, true); }

static void words(FILE *f, const char *name, const void *data, size_t bytes) {
    fprintf(f, "inline constexpr uint32_t %s[] = {", name);
    for (size_t i = 0; i < bytes; i += 4) {
        uint32_t w = 0;
        memcpy(&w, (const char *)data + i, bytes - i < 4 ? bytes - i : 4);
        fprintf(f, "%s0x%xu,", i % 40 ? " " : "\n    ", w);
    }
    fprintf(f, "\n};\n");
}

int main(int argc, char **argv) {
    FILE *f = argc == 2 ? fopen(argv[1], "w") : NULL;
    if (!f) return 2;
    fprintf(f, "// SPDX-License-Identifier: MIT\n// Written by tests/g77/turn_shader.c (drivers/experimental/mali-g77/metal/build.sh turn). Do not edit.\n#pragma once\n#include <stdint.h>\n\n"
               "namespace malum::mt6893_turn {\n\n"
               "struct Program {\n    const uint32_t *code;\n    uint32_t code_bytes;\n"
               "    const uint32_t *nir; /* the same for the software GPU of the tests, which runs no machine code */\n    uint32_t nir_bytes;\n"
               "    uint32_t registers, preload;\n"
               "    uint32_t system_words, parameters, fau_words; /* constants: the driver's words, all 0; which parameters; then the rest */\n"
               "    uint32_t fau[16];\n};\n\n");
    for (int n = 0; n < 3; n++) {
        struct blob nir;
        blob_init(&nir);
        struct a2m_program p;
        char err[256] = "";
        const struct a2m_options o = {.push_buffers.mask[0] = 1, .final_nir = keep, .ctx = &nir};
        if (!a2m_compile_ex(n == 2 ? burn() : shader(n == 1), NULL, &o, &p, err, sizeof(err)) || p.tls_size || p.wls_size || p.fau_words > 16) {
            fprintf(stderr, "%s: tls %u, wls %u, fau %u\n", err, p.tls_size, p.wls_size, p.fau_words);
            return 1;
        }
        const char *name = (const char *[]){"Bytes8", "Half", "Burn"}[n];
        char id[32];
        uint32_t parameters = 0;
        for (uint32_t i = 0; i < p.fau_words; i++)
            if (p.fau_from_buffer[i / 32] >> i % 32 & 1) {
                if (i != p.sysval_words + parameters) return 1;
                p.fau[i] = (p.fau[i] & 0xffff) / 4;
                parameters++;
            }
        snprintf(id, sizeof(id), "k%sCode", name), words(f, id, p.code, p.size);
        snprintf(id, sizeof(id), "k%sNir", name), words(f, id, nir.data, nir.size);
        fprintf(f, "inline constexpr Program k%s{k%sCode, %u, k%sNir, %u, %u, %#x, %u, %u, %u, {", name, name, p.size, name, (unsigned)nir.size,
                p.work_regs, (unsigned)(p.preload >> 48), p.sysval_words, parameters, p.fau_words);
        for (uint32_t i = 0; i < p.fau_words; i++)
            fprintf(f, "%s%#xu", i ? ", " : "", p.fau[i]);
        fprintf(f, "}};\n\n");
        printf("%s: %u instructions, %.2f cycles per thread (%s), %u registers\n", name, p.instrs, p.cycles, p.bound, p.work_regs);
        a2m_disassemble(&p, stdout);
        a2m_program_finish(&p);
        blob_finish(&nir);
    }
    fprintf(f, "/* The burn program: %u threads for each group, and what all their results add up to (burn_sum() in turn_shader.c). */\n"
               "inline constexpr uint32_t kBurnRounds = %u, kBurnX = %u, kBurnY = %u, kBurnLayers = %u, kBurnSum = %#xu, kBurnFewLayers = %u, "
               "kBurnFewSum = %#xu;\n\n",
            16u, BURN_ROUNDS, BURN_X, BURN_Y, BURN_LAYERS, burn_sum(BURN_LAYERS), BURN_FEW_LAYERS, burn_sum(BURN_FEW_LAYERS));
    fprintf(f, "} // namespace malum::mt6893_turn\n");
    return fclose(f) != 0;
}
