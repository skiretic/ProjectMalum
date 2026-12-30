// SPDX-License-Identifier: MIT
/* NVRAM variables of the MT6893 port live in memory only (nvram_controller.cpp): there is no boot partition for the
 * file that nvram_persist.cpp keeps on the Raspberry Pi 5. Every start begins with an empty bank from pack.py. */
#include "nvram_persist.hpp"

namespace malum::nvram {

void attach_store(const char *, IOService *) noexcept {}
void save(const uint8_t *, uint32_t) noexcept {}
void finish_saving(const uint8_t *, uint32_t) noexcept {}

} // namespace malum::nvram
