// SPDX-License-Identifier: MIT
#pragma once
/* What may be sent to the UFS device. The internal storage also holds the machine's firmware and calibration data, so this
 * is a list of what is allowed, checked in the one place that rings a doorbell, on the request as it lies in memory for
 * the controller. It does not trust the code that built the request.
 *
 * Data is written only by WRITE(10), only to one logical unit and only inside its write window. There is no other
 * command that changes stored data or settings: no format, unmap, write buffer or mode select, no RPMB or boot unit, no
 * descriptor or attribute writes, and of the flags only fDeviceInit during a cold start. A cold start may also set
 * attributes of this end of the link, which is no storage (uic_allowed()).
 *
 * There are four builds, and all but the last may go to the device (boards/experimental/retroid-pocket-4-pro/boot/pack.py):
 *   - the default: even these two are gone, with the cache flush and the link startup. only_reads() lets nothing pass but
 *     reads.
 *   - MALUM_UFS_LINK_START: the same, and a cold start with its link commands and fDeviceInit.
 *   - MALUM_UFS_USERDATA: also writes, only to the fixed blocks of ufs_userdata.hpp, whatever the window says.
 *   - MALUM_UFS_WRITES: writes to any window, for QEMU. */

#include <stddef.h>
#include <stdint.h>

#include "mt6893_write_window.hpp"
#include "ufs_proto.hpp"
#include "ufs_userdata.hpp"

namespace malum::ufs {

using mt6893_msdc::Guid;
using mt6893_msdc::WriteWindow;

#if defined(MALUM_UFS_WRITES) + defined(MALUM_UFS_LINK_START) + defined(MALUM_UFS_USERDATA) > 1
#error "one build either writes or is for the device"
#endif
#ifdef MALUM_UFS_USERDATA
inline constexpr bool kUserdataBuild = true;
#else
inline constexpr bool kUserdataBuild = false;
#endif
#if defined(MALUM_UFS_WRITES) || defined(MALUM_UFS_USERDATA)
inline constexpr bool kWriteBuild = true;
#else
inline constexpr bool kWriteBuild = false;
#endif
#ifdef MALUM_UFS_LINK_START
inline constexpr bool kLinkStartBuild = true;
#else
inline constexpr bool kLinkStartBuild = false;
#endif

inline constexpr uint8_t kNoUnit = 0xFFu;
inline constexpr uint8_t kMaxUnits = 8u; /* bit 7 selects well-known units: RPMB, boot, device, report LUNs */

struct Policy {
    uint8_t unit = kNoUnit; /* the logical unit with the data, once it is known */
    uint64_t blocks = 0u;   /* and its size */
    bool unit_writable =
        false; /* its own descriptor says: normal memory, not a boot unit, not write protected */
    bool cold_start = false; /* fDeviceInit may be set */
    WriteWindow window;      /* in blocks of that unit */

    constexpr bool may_write(uint64_t lba, uint64_t count) const noexcept {
        return unit < kMaxUnits && unit_writable && window.allows(lba, count) && lba < blocks &&
               count <= blocks - lba;
    }
};

inline constexpr bool zero(const uint8_t *p, uint32_t from, uint32_t to) noexcept {
    for (uint32_t i = from; i < to; ++i)
        if (p[i] != 0u) return false;
    return true;
}

/* Requests that leave the device as it is, whatever their other fields say. */
inline constexpr bool only_reads(const TransferEntry &e, const Upiu &u) noexcept {
    if ((e.word[0] >> 25 & 3u) == static_cast<uint32_t>(Direction::ToDevice)) return false;
    const uint8_t *b = u.byte;
    if (b[0] == kNopOut) return true;
    if (b[0] ==
        kQueryRequest) /* function: standard read; opcode: read a descriptor, an attribute or a flag */
        return b[5] == 0x01u && (b[12] == 1u || b[12] == 3u || b[12] == 5u);
    return b[0] == kCommand && (b[1] & kFlagWrite) == 0u &&
           (b[16] == kTestUnitReady || b[16] == kInquiry || b[16] == kReadCapacity10 || b[16] == kRead10);
}

/* Setting fDeviceInit, which only asks the device to finish its start. The device clears it by itself. */
inline constexpr bool is_device_init(const TransferEntry &e, const Upiu &u) noexcept {
    const uint8_t *b = u.byte;
    return (e.word[0] >> 25 & 3u) == static_cast<uint32_t>(Direction::None) && b[0] == kQueryRequest &&
           b[5] == 0x81u && b[12] == static_cast<uint8_t>(Query::SetFlag) && b[13] == kFlagDeviceInit &&
           zero(b, 14u, kUpiuBytes);
}

/* Null if the request may go out, or why not. `descriptor` is the address that belongs to this tag, `segments` and
 * `data_bytes` what the driver put into its segment table. */
inline constexpr const char *refuse(const TransferEntry &e, const Upiu &u, uint32_t tag, uint64_t descriptor,
                                    uint32_t segments, uint32_t data_bytes, const Policy &policy) noexcept {
    const auto entry_is = [&](Direction dir, bool has_data) {
        const TransferEntry want = transfer_entry(descriptor, dir, segments);
        for (uint32_t i = 0u; i < 8u; ++i)
            if (e.word[i] != want.word[i]) return false;
        return has_data ? segments != 0u && segments <= kMaxSegments && data_bytes == get32(u.byte + 12)
                        : segments == 0u && data_bytes == 0u;
    };
    const uint8_t *b = u.byte;
    if (!kWriteBuild && !only_reads(e, u) && !(kLinkStartBuild && policy.cold_start && is_device_init(e, u)))
        return kLinkStartBuild ? "NOT A READ, in the link-start build" : "NOT A READ, in a read-only build";
    if (b[3] != tag || tag >= kMaxSlots) return "wrong tag";

    if (b[0] == kNopOut) {
        if (!entry_is(Direction::None, false) || !zero(b, 1u, 3u) || !zero(b, 4u, kUpiuBytes))
            return "a NOP with contents";
        return nullptr;
    }

    if (b[0] == kQueryRequest) {
        /* The descriptor comes back in the response, not through segments. */
        if (!entry_is(Direction::None, false) || !zero(b, 1u, 3u) || b[4] != 0u || !zero(b, 6u, 12u) ||
            !zero(b, 15u, 18u) || !zero(b, 20u, kUpiuBytes))
            return "a query with unexpected fields";
        const uint32_t length = get16(b + 18);
        switch (b[12]) {
        case static_cast<uint8_t>(Query::ReadDescriptor):
            return b[5] == 0x01u && length == kMaxDescriptorBytes ? nullptr : "a bad descriptor read";
        case static_cast<uint8_t>(Query::ReadAttribute):
        case static_cast<uint8_t>(Query::ReadFlag):
            return b[5] == 0x01u && length == 0u ? nullptr : "a bad attribute or flag read";
        case static_cast<uint8_t>(Query::SetFlag):
            return b[5] == 0x81u && length == 0u && b[13] == kFlagDeviceInit && b[14] == 0u &&
                           policy.cold_start
                       ? nullptr
                       : "a flag write";
        default:
            return "a query that changes settings";
        }
    }

    if (b[0] != kCommand) return "an unknown transaction";
    if (!zero(b, 4u, 12u)) return "a command with unexpected fields";
    if (b[2] >= kMaxUnits) return "a well-known logical unit";
    if (policy.unit != kNoUnit && b[2] != policy.unit) return "another logical unit";
    const uint32_t bytes = get32(b + 12);
    const uint8_t *cdb = b + 16;
    switch (cdb[0]) {
    case kTestUnitReady:
        return entry_is(Direction::None, false) && b[1] == 0u && bytes == 0u && zero(cdb, 1u, 16u)
                   ? nullptr
                   : "a bad TEST UNIT READY";
    case kInquiry:
        return entry_is(Direction::ToHost, true) && b[1] == kFlagRead && bytes == kInquiryBytes &&
                       zero(cdb, 1u, 3u) && get16(cdb + 3) == bytes && zero(cdb, 5u, 16u)
                   ? nullptr
                   : "a bad INQUIRY";
    case kReadCapacity10:
        return entry_is(Direction::ToHost, true) && b[1] == kFlagRead && bytes == kCapacityBytes &&
                       zero(cdb, 1u, 16u)
                   ? nullptr
                   : "a bad READ CAPACITY";
    case kSynchronizeCache10:
        /* The whole unit. It stores what the device has accepted before, so without a window it is not needed. */
        if (policy.unit == kNoUnit || !policy.unit_writable || !policy.window.open)
            return "a cache flush without a write window";
        return entry_is(Direction::None, false) && b[1] == 0u && bytes == 0u && zero(cdb, 1u, 16u)
                   ? nullptr
                   : "a bad SYNCHRONIZE CACHE";
    case kRead10:
    case kWrite10: {
        const bool write = cdb[0] == kWrite10;
        const uint32_t lba = get32(cdb + 2), count = get16(cdb + 7);
        if (policy.unit == kNoUnit) return "a transfer before the logical unit is known";
        if (!entry_is(write ? Direction::ToDevice : Direction::ToHost, true) ||
            b[1] != (write ? kFlagWrite : kFlagRead) || (cdb[1] & ~kForceUnitAccess) != 0u || cdb[6] != 0u ||
            !zero(cdb, 9u, 16u))
            return "a bad READ or WRITE";
        if (count == 0u || count > kMaxRequestBytes / kBlockBytes || bytes != count * kBlockBytes)
            return "a transfer of a wrong size";
        if (lba >= policy.blocks || count > policy.blocks - lba) return "a transfer past the end";
        if (write && !policy.may_write(lba, count)) return "A WRITE OUTSIDE THE WINDOW";
        if (write && kUserdataBuild && !userdata::may_write(b[2], policy.blocks, lba, count))
            return "A WRITE OUTSIDE USERDATA";
        return nullptr;
    }
    default:
        return "a SCSI command that is not on the list";
    }
}

/* One entry of a request's segment table, by its form alone. */
inline constexpr const char *refuse(const Segment &s) noexcept {
    if ((s.address & 3u) != 0u || s.reserved != 0u) return "a bad segment";
    if (s.bytes_minus_1 >= kMaxSegmentBytes || (s.bytes_minus_1 & 3u) != 3u)
        return "a segment of a wrong size";
    return nullptr;
}

/* Task management: only for one task of the data unit. */
inline constexpr const char *refuse(const TaskEntry &t, const Policy &policy) noexcept {
    const uint8_t *b = t.request.byte;
    const auto function = static_cast<Task>(b[5]);
    if (function != Task::Abort && function != Task::Query) return "a task function that is not on the list";
    if (b[2] >= kMaxUnits || b[2] != policy.unit || b[19] >= kMaxSlots) return "a task of another unit";
    const TaskEntry want = task_entry(function, b[2], b[19], b[3]);
    for (uint32_t i = 0u; i < 4u; ++i)
        if (t.word[i] != want.word[i]) return "a bad task entry";
    for (uint32_t i = 0u; i < kUpiuBytes; ++i)
        if (b[i] != want.request.byte[i]) return "a bad task request";
    return nullptr;
}

/* A cold start resets the device, starts the link and sets fDeviceInit. It is not in the default build. */
inline constexpr bool cold_start_allowed(bool wanted) noexcept {
    return wanted && (kWriteBuild || kLinkStartBuild);
}

/* Link commands. Attributes are set only during a cold start, only at this end of the link, and only these: all are
 * lost with the next controller reset. */
inline constexpr bool uic_allowed(uint32_t command, uint32_t argument, uint32_t value,
                                  bool cold_start) noexcept {
    if (command == kUicGet || command == kUicPeerGet) return true;
    if (!cold_start_allowed(cold_start)) return false;
    if (command == kUicLinkStartup) return true;
    if (command != kUicSet || (argument & 0xFFFFu) != 0u) return false;
    const uint32_t id = argument >> 16;
    switch (id) {
    case kPaLocalTxLcc:
    case kMtkPowerDown:
        return value == 0u;
    case kPaTxGear:
    case kPaRxGear:
        return value >= 1u && value <= kMaxGear;
    case kPaActiveTxLanes:
    case kPaActiveRxLanes:
        return value >= 1u && value <= kMaxLanes;
    case kPaTxTermination:
    case kPaRxTermination:
        return value == 1u;
    case kPaHsSeries:
        return value == kSeriesB;
    case kPaTxHsAdapt:
        return value == kAdaptInitial || value == kAdaptNone;
    case kPaPowerMode:
        return value == kFastMode;
    case kMtkDebugClock:
    case kMtkSavePower:
        return true; /* clock gating inside the controller */
    default:
        if (id >= kPaPowerModeData && id < kPaPowerModeData + 6u)
            return value == kLinkTimeouts[(id - kPaPowerModeData) % 3u];
        return id >= kDmeLocalTimeouts && id < kDmeLocalTimeouts + 3u &&
               value == kLinkTimeouts[id - kDmeLocalTimeouts];
    }
}

} // namespace malum::ufs
