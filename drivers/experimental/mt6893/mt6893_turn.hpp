// SPDX-License-Identifier: MIT
#pragma once
/* One small job of the Mali-G77 that turns WindowServer's landscape picture (half floats or bytes) onto the upright panel. The CPU neither
 * reads the picture nor writes the panel. The code is in mt6893_turn_shader.h, made by tests/g77/turn_shader.c. No kernel calls:
 * mt6893_gpu_client.cpp runs it, tests/g77/turn_test.cpp on the software GPU. */
#include "../mali-g77/metal/g77_desc.h"
#include "mt6893_turn_shader.h"

namespace malum::mt6893_turn {

/* The job's memory, seen by the GPU at `va`: job and descriptors, then both programs. */
inline constexpr uint32_t kJobAt = 0u, kStorageAt = 128u, kTablesAt = 192u, kFauAt = 320u,
                          kProgramsAt = 4096u, kEach = 16384u;
inline constexpr uint32_t kBytes = kProgramsAt + 2u * kEach;
inline constexpr uint32_t kTables = 8u;
/* what tests/g77/turn_shader.c divides the picture into: 4x4 pixels, 4 of them down a band of 16 rows, the bands */
inline constexpr unsigned kThreads[3] = {16u, 1u, 1u},
                          kGroups[3] = {(1334u + 3u) / 4u, 4u, (750u + 15u) / 16u};

struct Copy {
    uint32_t source, source_pitch; /* GPU address of the first pixel; bytes */
    uint32_t panel, panel_pitch;
    bool half; /* RGBA half floats, else B, G, R, A bytes */
};

/* code, descriptor, then what the software GPU of the tests runs */
constexpr uint32_t descriptor_after(const Program &p) noexcept {
    return (p.code_bytes + 63u) & ~63u;
}
constexpr uint32_t program_bytes(const Program &p) noexcept {
    return descriptor_after(p) + 128u + ((p.nir_bytes + 3u) & ~3u);
}
constexpr uint32_t program_at(bool half) noexcept {
    return kProgramsAt + (half ? kEach : 0u);
}
static_assert(program_bytes(kBytes8) <= kEach && program_bytes(kHalf) <= kEach);

inline void copy_words(uint8_t *to, const uint32_t *from, uint32_t bytes) noexcept {
    for (uint32_t i = 0u; i < bytes / 4u; ++i)
        reinterpret_cast<uint32_t *>(to)[i] = from[i];
}

inline void write_program(uint8_t *memory, uint32_t va, uint32_t code, const Program &p,
                          uint32_t name) noexcept {
    const uint32_t at = code + descriptor_after(p);
    copy_words(memory + code, p.code, p.code_bytes);
    const struct g77_program program{.binary = va + code,
                                     .stage = G77_STAGE_COMPUTE,
                                     .registers = p.registers,
                                     .preload = p.preload,
                                     .helper_threads = 0,
                                     .full_warps = 0};
    ::g77_program(reinterpret_cast<uint32_t *>(memory + at), &program);
    /* struct mfv9_nir */
    auto *nir = reinterpret_cast<uint32_t *>(memory + at + 64u);
    nir[0] = 0x4E495239u;
    nir[1] = p.nir_bytes;
    nir[2] = name;
    nir[3] = 0x6B657874u;
    copy_words(memory + at + 128u, p.nir, (p.nir_bytes + 3u) & ~3u); /* the array has whole words */
}
/* Once, into zeroed memory. */
inline void write_programs(uint8_t *memory, uint32_t va) noexcept {
    write_program(memory, va, program_at(false), kBytes8, 0x7475726Du);
    write_program(memory, va, program_at(true), kHalf, 0x7475726Eu);
}

/* A run of the program at `code`, with groups of 16 threads. */
inline void write_run(uint8_t *memory, uint32_t va, const Program &p, uint32_t code,
                      const uint32_t *parameters, const unsigned (&groups)[3]) noexcept {
    for (uint32_t i = 0u; i < kFauAt + 64u; i += 4u)
        *reinterpret_cast<uint32_t *>(memory + i) = 0u;
    auto *fau = reinterpret_cast<uint32_t *>(memory + kFauAt);
    for (uint32_t i = p.system_words; i < p.fau_words; ++i)
        fau[i] = i < p.system_words + p.parameters ? parameters[p.fau[i]] : p.fau[i];
    g77_no_local_storage(reinterpret_cast<uint32_t *>(memory + kStorageAt));
    auto *job = reinterpret_cast<uint32_t *>(memory + kJobAt);
    g77_job_header(job, G77_JOB_COMPUTE, 1, 0, 0, 0, 0);
    const struct g77_shader_env env{.resources = (va + kTablesAt) | kTables,
                                    .shader = va + code + descriptor_after(p),
                                    .thread_storage = va + kStorageAt,
                                    .fau = va + kFauAt,
                                    .fau_count = (p.fau_words + 1u) / 2u,
                                    .attribute_offset = 0};
    g77_compute(job, kThreads, groups, 0, &env);
}
/* Before each run. The CPU's writes must reach memory before the GPU gets the job. */
inline void write_job(uint8_t *memory, uint32_t va, const Copy &c) noexcept {
    const uint32_t parameters[] = {c.source, c.source_pitch, c.panel, c.panel_pitch};
    write_run(memory, va, c.half ? kHalf : kBytes8, program_at(c.half), parameters, kGroups);
}

} // namespace malum::mt6893_turn
