// SPDX-License-Identifier: MIT
#pragma once
/* What rests while macOS has the display switched off (mt6893_screen_off.cpp). Everything stays as it is without malum_screen_off. */

#include <stdint.h>

namespace malum::mt6893_screen_off {

/* malum_screen_off is a sum of these. */
enum Part : uint32_t {
    kClocks = 1u,   /* the CPU stays at its start rows, unless there is work */
    kPolling = 2u,  /* touchscreen and volume keys are looked at less often */
    kFrames = 4u,   /* no interrupt at the end of each frame */
    kGpu = 8u,      /* the Mali's cores are off between jobs: mt6893_gpu_clock.cpp, with malum_gpu_clock=1 */
    kMeasure = 16u, /* nothing rests, but the log says what the battery gave: to compare with */
};
inline constexpr uint32_t kParts = kClocks | kPolling | kFrames | kGpu;

inline uint32_t g_resting = 0u; /* atomic: the parts that rest now. Only mt6893_screen_off.cpp writes it. */

inline bool rests(Part part) noexcept {
    return (__atomic_load_n(&g_resting, __ATOMIC_ACQUIRE) & part) != 0u;
}
/* How long a thread that polls sleeps now. */
inline uint32_t poll_ms(uint32_t usual, uint32_t resting) noexcept {
    return rests(kPolling) ? resting : usual;
}

void start() noexcept;
/* macOS switches the display on or off. From any thread that may take a lock; does not wait. */
void screen(bool on) noexcept;
/* Somebody wants the screen: everything is awake at once, and stays so for some seconds even if macOS does not switch it on. */
void hurry() noexcept;

} // namespace malum::mt6893_screen_off
