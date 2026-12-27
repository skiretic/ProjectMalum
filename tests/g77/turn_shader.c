/* turn_shader: writes malum-kext/mt6893_turn_shader.h, the machine code of the kernel that turns WindowServer's landscape picture onto the
 * upright panel (malum-kext/mt6893_turn.hpp). The kext has no shader compiler, so the code is kept in the repository; build.sh turn makes
 * it again and compares.
 *   turn_shader FILE
 * 16 threads do 4x4 pixels, and a task is a band of 16 rows of the picture: it reads and writes few cache lines at a time, and the cores
 * share the bands. Pixels past the edge repeat the last one. */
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
    fprintf(f, "// Written by tests/g77/turn_shader.c (malum-metal/g77/build.sh turn). Do not edit.\n#pragma once\n#include <stdint.h>\n\n"
               "namespace malum::mt6893_turn {\n\n"
               "struct Program {\n    const uint32_t *code;\n    uint32_t code_bytes;\n"
               "    const uint32_t *nir; /* the same for the software GPU of the tests, which runs no machine code */\n    uint32_t nir_bytes;\n"
               "    uint32_t registers, preload;\n"
               "    uint32_t system_words, parameters, fau_words; /* constants: the driver's words, all 0; which parameters; then the rest */\n"
               "    uint32_t fau[16];\n};\n\n");
    for (int half = 0; half < 2; half++) {
        struct blob nir;
        blob_init(&nir);
        struct a2m_program p;
        char err[256] = "";
        const struct a2m_options o = {.push_buffers = 1, .final_nir = keep, .ctx = &nir};
        if (!a2m_compile_ex(shader(half), NULL, &o, &p, err, sizeof(err)) || p.tls_size || p.wls_size || p.fau_words > 16) {
            fprintf(stderr, "%s: tls %u, wls %u, fau %u\n", err, p.tls_size, p.wls_size, p.fau_words);
            return 1;
        }
        const char *name = half ? "Half" : "Bytes8";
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
    fprintf(f, "} // namespace malum::mt6893_turn\n");
    return fclose(f) != 0;
}
