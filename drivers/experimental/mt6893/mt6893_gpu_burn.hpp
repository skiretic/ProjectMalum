// SPDX-License-Identifier: MIT
#pragma once
/* The load of the clock's test: a job that keeps the cores' arithmetic busy and whose results are known (tests/g77/turn_shader.c). */
#include "mt6893_turn.hpp"

namespace malum::mt6893_burn {

using mt6893_turn::kBurn;
inline constexpr uint32_t kProgramAt = 4096u, kBytes = kProgramAt + mt6893_turn::kEach;
inline constexpr uint32_t layers(bool few) noexcept {
    return few ? mt6893_turn::kBurnFewLayers : mt6893_turn::kBurnLayers;
}
inline constexpr uint32_t words(bool few) noexcept {
    return layers(few) * mt6893_turn::kBurnY * mt6893_turn::kBurnX * 16u;
}
/* A layer is one task for the hardware. No larger in any direction than the picture's, which works on the device. */
static_assert(mt6893_turn::kBurnX <= mt6893_turn::kGroups[0] &&
              mt6893_turn::kBurnY <= mt6893_turn::kGroups[1] &&
              mt6893_turn::kBurnLayers <= mt6893_turn::kGroups[2]);
inline constexpr uint32_t right_sum(bool few) noexcept {
    return few ? mt6893_turn::kBurnFewSum : mt6893_turn::kBurnSum;
}
inline constexpr uint32_t sum(const volatile uint32_t *results, uint32_t count) noexcept {
    uint32_t s = 2166136261u;
    for (uint32_t i = 0u; i < count; ++i)
        s = (s ^ results[i]) * 16777619u;
    return s;
}
static_assert(mt6893_turn::program_bytes(kBurn) <= mt6893_turn::kEach);

/* Into zeroed memory. */
inline void write(uint8_t *memory, uint32_t va, uint32_t results, bool few) noexcept {
    mt6893_turn::write_program(memory, va, kProgramAt, kBurn, 0x6275726Eu);
    const uint32_t parameters[] = {results, mt6893_turn::kBurnRounds};
    const unsigned count[3] = {mt6893_turn::kBurnX, mt6893_turn::kBurnY, layers(few)};
    mt6893_turn::write_run(memory, va, kBurn, kProgramAt, parameters, count);
}

} // namespace malum::mt6893_burn
