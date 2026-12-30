// SPDX-License-Identifier: MIT
#pragma once
/* No sleep on the Retroid Pocket 4 Pro for now (mt6893_awake.cpp). */

namespace malum::mt6893_awake {

/* From now on the system does not sleep, whatever the settings say. True if that is so, or if the boot-arg
 * malum_sleep=1 allows it. */
bool hold() noexcept;

} // namespace malum::mt6893_awake
