// SPDX-License-Identifier: MIT
#pragma once
/* The only place on the MT6893's internal storage that macOS may write, as fixed numbers. For the build with
 * MALUM_UFS_USERDATA, the only one with writes that may go to the device.
 *
 * The unit has 60 partitions, and all but one hold the machine's firmware, its calibration or another system. userdata was
 * Android's place for the user's files. Its last blocks stay free, so that no flash block is shared with the partition behind
 * it. The numbers are checked twice, independently: against the unit's table when the window is opened (ufs_window.hpp), and
 * for each request right before it is sent (ufs_guard.hpp). Another device with another table gets no disk. */

#include <stdint.h>

namespace malum::ufs::userdata {

inline constexpr uint8_t kUnit = 2u;
inline constexpr uint64_t kUnitBlocks = 31240192u;
inline constexpr uint32_t kPartitions = 60u, kPartition = 58u; /* counted from 1 */
inline constexpr char kName[] = "userdata";
inline constexpr uint64_t kFirst = 1927168u, kLast = 31231991u;
inline constexpr uint64_t kWriteLast = 31230975u; /* the last 4 MiB boundary in it */
static_assert(kFirst % 1024u == 0u && (kWriteLast + 1u) % 1024u == 0u && kWriteLast < kLast &&
              kLast - kWriteLast < 1024u);

inline constexpr bool may_write(uint32_t unit, uint64_t unit_blocks, uint64_t lba, uint64_t count) noexcept {
    return unit == kUnit && unit_blocks == kUnitBlocks && count != 0u && lba >= kFirst && lba <= kWriteLast &&
           count <= kWriteLast - lba + 1u;
}

} // namespace malum::ufs::userdata
