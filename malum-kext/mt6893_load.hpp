#pragma once
/* A test of the heat protection: malum_load=SECONDS keeps every core busy (mt6893_load.cpp). */

#include <stddef.h>
#include <stdint.h>

#include "mt6893_safety.hpp"

namespace malum::mt6893_load {

/* Works on x (16 doubles) and y (16 doubles) for `rounds` rounds, with coefficients that it loads again each round: two
 * multiply-adds, a load and a store in every cycle that has room for them. x and y stay near 1 for any number of rounds.
 * A wrong bit stays in the result, unless it is one of the last few and gets rounded away (1 in 40). Never touches v8 to
 * v15, whose halves belong to the caller; the kernel saves the others at every interrupt. */
struct alignas(64) Vectors {
    double x[16], y[16], c[8], out[8];
};
inline void vectors_begin(uint64_t (&bits)[sizeof(Vectors) / 8u]) noexcept {
    for (uint32_t i = 0u; i < 32u; ++i)
        bits[i] = 0x3FF0000000000000ULL + (static_cast<uint64_t>(i) << 47u); /* 1 to 1.97 */
    for (uint32_t i = 32u; i < 40u; ++i)
        bits[i] = 0x3FB0000000000000ULL + (static_cast<uint64_t>(i) << 46u); /* about 0.08 */
    for (uint32_t i = 40u; i < 48u; ++i)
        bits[i] = 0u;
}
#if defined(__aarch64__)
inline void vectors_run(uint64_t (&bits)[sizeof(Vectors) / 8u], uint64_t rounds) noexcept {
    uint64_t *const at = bits;
    __asm__ volatile(".arch_extension fp\n.arch_extension simd\n"
                     "ld1 {v16.2d-v19.2d}, [%1]\n"
                     "add x9, %1, #64\n"
                     "ld1 {v20.2d-v23.2d}, [x9], #64\n"
                     "ld1 {v24.2d-v27.2d}, [x9], #64\n"
                     "ld1 {v28.2d-v31.2d}, [x9], #64\n"
                     "1: ldp q0, q1, [x9]\n"
                     "ldp q2, q3, [x9, #32]\n"
                     "fmla v16.2d, v24.2d, v0.2d\n fmla v17.2d, v25.2d, v1.2d\n"
                     "fmla v18.2d, v26.2d, v2.2d\n fmla v19.2d, v27.2d, v3.2d\n"
                     "fmla v20.2d, v28.2d, v0.2d\n fmla v21.2d, v29.2d, v1.2d\n"
                     "fmla v22.2d, v30.2d, v2.2d\n fmla v23.2d, v31.2d, v3.2d\n"
                     "stp q16, q17, [x9, #64]\n"
                     "ldp q4, q5, [x9]\n"
                     "ldp q6, q7, [x9, #32]\n"
                     "fmls v24.2d, v16.2d, v4.2d\n fmls v25.2d, v17.2d, v5.2d\n"
                     "fmls v26.2d, v18.2d, v6.2d\n fmls v27.2d, v19.2d, v7.2d\n"
                     "fmls v28.2d, v20.2d, v4.2d\n fmls v29.2d, v21.2d, v5.2d\n"
                     "fmls v30.2d, v22.2d, v6.2d\n fmls v31.2d, v23.2d, v7.2d\n"
                     "stp q24, q25, [x9, #96]\n"
                     "subs %0, %0, #1\n"
                     "b.ne 1b\n"
                     "st1 {v16.2d-v19.2d}, [%1]\n"
                     "add x9, %1, #64\n"
                     "st1 {v20.2d-v23.2d}, [x9], #64\n"
                     "st1 {v24.2d-v27.2d}, [x9], #64\n"
                     "st1 {v28.2d-v31.2d}, [x9]\n"
                     : "+r"(rounds)
                     : "r"(at)
                     : "x9", "cc", "memory"
#ifdef MALUM_HOST_TEST /* the kext is built without vector registers: the compiler does not know their names there */
                       ,
                       "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7", "v16", "v17", "v18", "v19", "v20",
                       "v21", "v22", "v23", "v24", "v25", "v26", "v27", "v28", "v29", "v30", "v31"
#endif
    );
}
#endif
/* One number out of all the bits, for the comparison. */
inline uint64_t vectors_sum(const uint64_t (&bits)[sizeof(Vectors) / 8u]) noexcept {
    uint64_t sum = 0u;
    for (const uint64_t b : bits)
        sum = (sum << 7u | sum >> 57u) ^ b;
    return sum;
}

inline constexpr uint32_t kSecondsMax = 900u;
inline constexpr int32_t kChipStopMc = 95000;  /* well before the safety layer powers off, at 105 */
inline constexpr int32_t kBoardStopMc = 60000; /* the same, 70 */
inline constexpr uint32_t kOldMs = 3000u;
inline constexpr int32_t kLeastMv = 3500; /* the safety layer powers off at 3450, by the average */
inline constexpr int32_t kMostMa =
    3000; /* out of the battery; a careful guess until there are measurements */

/* Null, or why the load has to end now. */
inline constexpr const char *must_end(const mt6893_safety::Reading &r, uint32_t now_ms) noexcept {
    if (!r.protects) return "the safety layer does not watch, or may not power off or use the whole fan";
    if (now_ms - r.at_ms > kOldMs) return "the safety layer is late";
    if (r.stopping) return "the safety layer is powering off";
    if (!r.soc_ok || !r.board_ok) return "a temperature is missing";
    if (!r.exact) return "the calibration is missing";
    if (r.soc_mc >= kChipStopMc) return "THE CHIP IS TOO WARM";
    if (r.board_mc >= kBoardStopMc) return "THE BOARD IS TOO WARM";
    if (r.battery_ok && r.mv < kLeastMv) return "THE BATTERY IS TOO LOW";
    return nullptr;
}

/* Which counter a core has: this chip numbers its cores in MPIDR's second field, QEMU in the first. */
inline constexpr uint32_t core_of(uint64_t mpidr) noexcept {
    return static_cast<uint32_t>((mpidr >> 8 | mpidr) & 7u);
}

/* The clock from `additions` that each waited for the one before, in kHz. */
inline constexpr uint32_t khz(uint64_t additions, uint64_t ticks, uint64_t hz) noexcept {
    return ticks == 0u ? 0u : static_cast<uint32_t>(additions * (hz / 1000u) / ticks);
}
/* Does the clock belong to the row? Up to 3 % is the measurement's own. */
inline constexpr bool same_clock(uint32_t khz, uint32_t mhz) noexcept {
    return khz >= mhz * 970u && khz <= mhz * 1030u;
}

/* Off without the argument. */
void start() noexcept;

} // namespace malum::mt6893_load
