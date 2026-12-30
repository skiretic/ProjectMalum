// SPDX-License-Identifier: MIT
#pragma once
/* What the storage drivers count for the load report (mt6893_load_log.hpp). Index 0 is reading, 1 writing. */

#include <stdint.h>

namespace malum::mt6893_msdc {

struct DiskUse {
    uint64_t bytes[2], requests[2];
    uint64_t wait_us[2]; /* from the arrival of each request to its end: also behind other requests */
    uint64_t busy_us;    /* the card had something to do; it does one thing at a time */
    uint64_t longest_us; /* the longest wait since the last call of take_use() */
};

/* False if there is no card. */
bool take_use(DiskUse &out) noexcept;

} // namespace malum::mt6893_msdc

namespace malum::mt6893_ufs {
/* The same for the internal storage, but busy_us stays 0. */
bool take_use(mt6893_msdc::DiskUse &out) noexcept;
} // namespace malum::mt6893_ufs
