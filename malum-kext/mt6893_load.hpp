#pragma once
/* A test of the heat protection: malum_load=SECONDS keeps every core busy (mt6893_load.cpp). */

#include <stddef.h>
#include <stdint.h>

#include "mt6893_safety.hpp"

namespace malum::mt6893_load {

inline constexpr uint32_t kSecondsMax = 600u;
inline constexpr int32_t kChipStopMc = 95000;  /* well before the safety layer powers off, at 105 */
inline constexpr int32_t kBoardStopMc = 60000; /* the same, 70 */
inline constexpr uint32_t kOldMs = 3000u;

/* Null, or why the load has to end now. */
inline constexpr const char *must_end(const mt6893_safety::Reading &r, uint32_t now_ms) noexcept {
    if (!r.protects) return "the safety layer does not watch, or may not power off or use the whole fan";
    if (now_ms - r.at_ms > kOldMs) return "the safety layer is late";
    if (r.stopping) return "the safety layer is powering off";
    if (!r.soc_ok || !r.board_ok) return "a temperature is missing";
    if (!r.exact) return "the calibration is missing";
    if (r.soc_mc >= kChipStopMc) return "THE CHIP IS TOO WARM";
    if (r.board_mc >= kBoardStopMc) return "THE BOARD IS TOO WARM";
    return nullptr;
}

/* Which counter a core has: this chip numbers its cores in MPIDR's second field, QEMU in the first. */
inline constexpr uint32_t core_of(uint64_t mpidr) noexcept {
    return static_cast<uint32_t>((mpidr >> 8 | mpidr) & 7u);
}

/* Off without the argument. */
void start() noexcept;

} // namespace malum::mt6893_load
