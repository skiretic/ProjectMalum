// SPDX-License-Identifier: MIT
#pragma once
/* Which cores are the small ones, for programs that show the cores (mt6893_cpu_labels.cpp). */

#include <stdint.h>

namespace malum::mt6893_cpu_labels {

struct Label {
    char type[2];      /* "E" or "P", as in the device tree of a Mac */
    uint32_t l2_bytes; /* as the cores' own registers say; all share 2 MB of L3 */
};

/* The number of a core from its "reg", an MPIDR: the MT6893 counts in Aff1, QEMU in Aff0. */
inline constexpr uint32_t core_number(uint32_t reg) noexcept {
    return (reg >> 8 & 0xFFu) != 0u ? reg >> 8 & 0xFFu : reg & 0xFFu;
}

/* Four Cortex-A55, three Cortex-A78 and one with a larger cache. */
inline constexpr Label label(uint32_t core, uint32_t first_big) noexcept {
    if (core < first_big) return {"E", 128u << 10};
    return {"P", core == 7u ? 512u << 10 : 256u << 10};
}

/* The first big core: 4, or malum_cpu_first_big for QEMU, which has only one kind. */
uint32_t first_big() noexcept;

/* malum_cpu_labels=0 leaves the registry as it is. */
void publish() noexcept;

} // namespace malum::mt6893_cpu_labels
