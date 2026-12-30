// SPDX-License-Identifier: MIT
#pragma once
/* UFS host controller registers, transfer descriptors and UPIUs. No kernel dependencies, host-tested.
 * The layouts are those of JEDEC JESD223 (UFSHCI 3.0) and JESD220 (UFS 3.1), but they came through a fact sheet and
 * were compared with OpenBSD's ufshcireg.h and FreeBSD's ufshci_reg.h (BSD), not with the standards themselves.
 * MediaTek's attributes: Linux's drivers/ufs/host/ufs-mediatek.h (GPL-2.0). Descriptors are little-endian, UPIUs
 * big-endian. */

#include <stddef.h>
#include <stdint.h>

namespace malum::ufs {

inline constexpr uint32_t kBlockBytes = 4096u; /* the only logical block size that this driver takes */

/* Host controller registers */
inline constexpr uint32_t kRegCap = 0x00u, kRegVersion = 0x08u, kRegAhit = 0x18u, kRegIs = 0x20u,
                          kRegIe = 0x24u, kRegHcs = 0x30u, kRegHce = 0x34u, kRegUecPa = 0x38u,
                          kRegUecDl = 0x3Cu, kRegUecN = 0x40u, kRegUecT = 0x44u, kRegUecDme = 0x48u,
                          kRegIntAggr = 0x4Cu, kRegTrlBase = 0x50u, kRegTrlBaseHigh = 0x54u,
                          kRegTrlDoorbell = 0x58u, kRegTrlClear = 0x5Cu, kRegTrlRun = 0x60u,
                          kRegTmlBase = 0x70u, kRegTmlBaseHigh = 0x74u, kRegTmlDoorbell = 0x78u,
                          kRegTmlClear = 0x7Cu, kRegTmlRun = 0x80u, kRegUicCmd = 0x90u, kRegUicArg1 = 0x94u,
                          kRegUicArg2 = 0x98u, kRegUicArg3 = 0x9Cu;

inline constexpr uint32_t kCap64Bit = 1u << 24;
inline constexpr uint32_t cap_slots(uint32_t cap) noexcept {
    return (cap & 0x1Fu) + 1u;
}
inline constexpr uint32_t cap_task_slots(uint32_t cap) noexcept {
    return ((cap >> 16) & 7u) + 1u;
}

inline constexpr uint32_t kIsTransferDone = 1u << 0, kIsUicError = 1u << 2, kIsPowerMode = 1u << 4,
                          kIsHibernExit = 1u << 5, kIsHibernEnter = 1u << 6, kIsLinkLost = 1u << 7,
                          kIsTaskDone = 1u << 9, kIsUicDone = 1u << 10, kIsDeviceFatal = 1u << 11,
                          kIsUtpError = 1u << 12, kIsHostFatal = 1u << 16, kIsBusFatal = 1u << 17,
                          kIsCryptoFatal = 1u << 18;
/* After one of these the controller has to be reset. */
inline constexpr uint32_t kIsFatal =
    kIsDeviceFatal | kIsHostFatal | kIsBusFatal | kIsCryptoFatal | kIsLinkLost | kIsHibernEnter;
inline constexpr uint32_t kIeWanted = kIsTransferDone | kIsUicError | kIsUtpError | kIsFatal;

inline constexpr uint32_t kHcsDevicePresent = 1u << 0, kHcsTransferReady = 1u << 1, kHcsTaskReady = 1u << 2,
                          kHcsUicReady = 1u << 3;
inline constexpr uint32_t kHcsPowerMode = 7u << 8, kPowerModeOk = 1u << 8; /* the last gear change */
inline constexpr uint32_t kUecDlPaInit = 1u << 13; /* data link layer: PA_INIT_ERROR, needs a reset */

/* UIC commands */
inline constexpr uint32_t kUicGet = 0x01u, kUicSet = 0x02u, kUicPeerGet = 0x03u, kUicLinkStartup = 0x16u;
/* The attributes that this driver reads: M-PHY adapter, link as it is now. */
inline constexpr uint32_t kPaActiveTxLanes = 0x1560u, kPaTxGear = 0x1568u, kPaHsSeries = 0x156Au,
                          kPaPowerMode = 0x1571u, kPaActiveRxLanes = 0x1580u, kPaRxGear = 0x1583u;

/* What a cold start sets as well. */
inline constexpr uint32_t kPaLocalTxLcc = 0x155Eu, kPaConnectedTxLanes = 0x1561u, kPaTxTermination = 0x1569u,
                          kPaConnectedRxLanes = 0x1581u, kPaRxTermination = 0x1584u, kPaMaxRxHsGear = 0x1587u,
                          kPaLocalVersion = 0x15A9u, kPaPowerModeData = 0x15B0u, kPaTxHsAdapt = 0x15D4u,
                          kDmeLocalTimeouts = 0xD041u;
inline constexpr uint32_t kFastMode = 0x11u, kSeriesB = 2u, kAdaptInitial = 1u, kAdaptNone = 3u,
                          kVersion18 = 5u, kMaxGear = 4u, kMaxLanes = 2u;
/* MediaTek's, in the same numbering */
inline constexpr uint32_t kMtkDebugClock = 0xD0A1u, kMtkSavePower = 0xD0A6u, kMtkPowerDown = 0xD0A8u;
/* Data link timeouts for flow control, replay and acknowledgement: the standard's defaults, for each traffic class. */
inline constexpr uint32_t kLinkTimeouts[3] = {8191u, 65535u, 32767u};

/* Transfer request: one 32-byte entry in the list, pointing to a command descriptor of our own fixed layout. */
struct TransferEntry {
    uint32_t word[8];
};
struct Segment { /* PRDT entry */
    uint32_t address, address_high, reserved, bytes_minus_1;
};
static_assert(sizeof(TransferEntry) == 32u && sizeof(Segment) == 16u);

inline constexpr uint32_t kMaxSlots = 32u;
inline constexpr uint32_t kResponseOffset = 512u, kResponseBytes = 512u, kSegmentsOffset = 1024u;
inline constexpr uint32_t kMaxSegments = 192u;
inline constexpr uint32_t kDescriptorBytes = kSegmentsOffset + kMaxSegments * sizeof(Segment);
static_assert(kDescriptorBytes == 4096u);
inline constexpr uint32_t kMaxSegmentBytes = 256u * 1024u;
inline constexpr uint32_t kMaxRequestBytes = 1024u * 1024u;

enum class Direction : uint32_t { None = 0u, ToDevice = 1u, ToHost = 2u };
inline constexpr uint32_t kOcsSuccess = 0u, kOcsInvalid = 0xFu;

inline constexpr TransferEntry transfer_entry(uint64_t descriptor, Direction dir,
                                              uint32_t segments) noexcept {
    /* command type 1: UFS storage. The controller overwrites the invalid status when it is done. */
    return {{(1u << 28) | (static_cast<uint32_t>(dir) << 25) | (1u << 24), 0u, kOcsInvalid, 0u,
             static_cast<uint32_t>(descriptor), static_cast<uint32_t>(descriptor >> 32),
             ((kResponseOffset / 4u) << 16) | (kResponseBytes / 4u),
             ((kSegmentsOffset / 4u) << 16) | segments}};
}

/* UPIUs */
inline constexpr uint32_t kUpiuBytes = 32u;
struct Upiu {
    uint8_t byte[kUpiuBytes];
};
inline constexpr uint8_t kNopOut = 0x00u, kCommand = 0x01u, kTaskRequest = 0x04u, kQueryRequest = 0x16u,
                         kNopIn = 0x20u, kResponse = 0x21u, kTaskResponse = 0x24u, kQueryResponse = 0x36u;
inline constexpr uint8_t kFlagRead = 0x40u, kFlagWrite = 0x20u;

inline constexpr uint32_t get16(const uint8_t *p) noexcept {
    return (uint32_t{p[0]} << 8) | p[1];
}
inline constexpr uint32_t get32(const uint8_t *p) noexcept {
    return (get16(p) << 16) | get16(p + 2);
}
inline constexpr uint64_t get64(const uint8_t *p) noexcept {
    return (uint64_t{get32(p)} << 32) | get32(p + 4);
}
inline constexpr void put16(uint8_t *p, uint32_t v) noexcept {
    p[0] = static_cast<uint8_t>(v >> 8);
    p[1] = static_cast<uint8_t>(v);
}
inline constexpr void put32(uint8_t *p, uint32_t v) noexcept {
    put16(p, v >> 16);
    put16(p + 2, v);
}

/* SCSI commands (SBC-3, SPC-4) */
inline constexpr uint8_t kTestUnitReady = 0x00u, kInquiry = 0x12u, kReadCapacity10 = 0x25u, kRead10 = 0x28u,
                         kWrite10 = 0x2Au, kSynchronizeCache10 = 0x35u;
inline constexpr uint32_t kInquiryBytes = 36u, kCapacityBytes = 8u;
inline constexpr uint8_t kForceUnitAccess = 0x08u;

inline constexpr Upiu command_upiu(uint32_t tag, uint8_t lun, Direction dir, uint32_t bytes,
                                   uint8_t opcode) noexcept {
    Upiu u{};
    u.byte[0] = kCommand;
    u.byte[1] = dir == Direction::ToHost ? kFlagRead : dir == Direction::ToDevice ? kFlagWrite : uint8_t{0};
    u.byte[2] = lun;
    u.byte[3] = static_cast<uint8_t>(tag);
    put32(u.byte + 12, bytes);
    u.byte[16] = opcode;
    return u;
}

/* READ(10), WRITE(10): the caller has checked the block number and the count. */
inline constexpr Upiu read_write_upiu(uint32_t tag, uint8_t lun, bool write, bool fua, uint32_t lba,
                                      uint32_t blocks) noexcept {
    Upiu u = command_upiu(tag, lun, write ? Direction::ToDevice : Direction::ToHost, blocks * kBlockBytes,
                          write ? kWrite10 : kRead10);
    u.byte[17] = fua ? kForceUnitAccess : uint8_t{0};
    put32(u.byte + 18, lba);
    put16(u.byte + 23, blocks);
    return u;
}

inline constexpr Upiu inquiry_upiu(uint32_t tag, uint8_t lun) noexcept {
    Upiu u = command_upiu(tag, lun, Direction::ToHost, kInquiryBytes, kInquiry);
    put16(u.byte + 19, kInquiryBytes);
    return u;
}

/* Queries. The only one that changes anything is setting fDeviceInit, which asks the device to finish its start. */
enum class Query : uint8_t { ReadDescriptor = 1u, ReadAttribute = 3u, ReadFlag = 5u, SetFlag = 6u };
inline constexpr uint8_t kFlagDeviceInit = 0x01u;
inline constexpr uint8_t kDescDevice = 0x00u, kDescUnit = 0x02u;
inline constexpr uint32_t kMaxDescriptorBytes = 255u;

inline constexpr Upiu query_upiu(uint32_t tag, Query op, uint8_t idn, uint8_t index) noexcept {
    Upiu u{};
    u.byte[0] = kQueryRequest;
    u.byte[3] = static_cast<uint8_t>(tag);
    u.byte[5] = op == Query::SetFlag ? 0x81u : 0x01u; /* standard write or read request */
    u.byte[12] = static_cast<uint8_t>(op);
    u.byte[13] = idn;
    u.byte[14] = index;
    if (op == Query::ReadDescriptor) put16(u.byte + 18, kMaxDescriptorBytes);
    return u;
}

/* Task management: 80 bytes, the request and the response UPIU inside the list entry itself. */
struct TaskEntry {
    uint32_t word[4];
    Upiu request, response;
};
static_assert(sizeof(TaskEntry) == 80u);
enum class Task : uint8_t { Abort = 0x01u, Query = 0x80u };
inline constexpr uint32_t kTaskComplete = 0x00u, kTaskSucceeded = 0x08u;

inline constexpr TaskEntry task_entry(Task function, uint8_t lun, uint32_t tag, uint32_t own_tag) noexcept {
    TaskEntry t{};
    t.word[0] = 1u << 24;
    t.word[2] = kOcsInvalid;
    t.request.byte[0] = kTaskRequest;
    t.request.byte[2] = lun;
    t.request.byte[3] = static_cast<uint8_t>(own_tag);
    t.request.byte[5] = static_cast<uint8_t>(function);
    t.request.byte[15] = lun;
    t.request.byte[19] = static_cast<uint8_t>(tag);
    return t;
}

/* What a finished transfer request means. */
enum class Outcome : uint8_t {
    Ok,
    Busy,      /* the device wants it again later */
    Attention, /* unit attention: something happened to the device, ask again */
    Reset,     /* like Attention, and the device lost what was in its cache */
    Failed,    /* the device refused: again would not help */
    Broken,    /* the transport went wrong: again may help */
};

/* `ocs`: the controller's own verdict. `expected`: the transaction code that answers this request. */
inline constexpr Outcome judge(uint32_t ocs, const uint8_t *r, uint8_t expected, uint8_t lun,
                               uint32_t tag) noexcept {
    if ((ocs & 0xFFu) != kOcsSuccess) return Outcome::Broken;
    if ((r[0] & 0x3Fu) != expected || r[3] != tag) return Outcome::Broken;
    if (expected == kNopIn) return r[6] == 0u ? Outcome::Ok : Outcome::Broken;
    if (expected == kQueryResponse) return r[6] == 0u ? Outcome::Ok : Outcome::Failed;
    if (r[2] != lun) return Outcome::Broken;
    if (r[6] != 0u) return Outcome::Failed; /* target failure */
    switch (r[7]) {
    case 0x00u: /* good; an underflow or overflow of a transfer of fixed size is an error */
        return (r[1] & 0x60u) == 0u && get32(r + 12) == 0u ? Outcome::Ok : Outcome::Broken;
    case 0x08u: /* busy */
    case 0x28u: /* task set full */
        return Outcome::Busy;
    case 0x02u: { /* check condition, with sense data after its 2-byte length */
        const uint8_t *sense = r + 34;
        const uint8_t format = sense[0] & 0x7Fu;
        if (get16(r + 32) < 14u || (format != 0x70u && format != 0x71u)) return Outcome::Failed;
        const uint32_t key = sense[2] & 0xFu;
        if (key == 0x6u) return sense[12] == 0x29u ? Outcome::Reset : Outcome::Attention;
        if (key == 0x2u && sense[12] == 0x04u && sense[13] == 0x01u)
            return Outcome::Busy;                               /* becoming ready */
        return key == 0xBu ? Outcome::Broken : Outcome::Failed; /* aborted command */
    }
    default:
        return Outcome::Failed;
    }
}

/* Unit descriptor */
struct Unit {
    bool enabled;
    uint8_t boot_id;       /* 0: not a boot LU */
    uint8_t write_protect; /* 0: none */
    uint8_t block_shift;
    uint8_t memory_type;  /* 0: normal */
    uint32_t queue_depth; /* 0: shared by all LUs */
    uint64_t blocks;
};
inline constexpr uint32_t kUnitBytes = 0x23u;
inline constexpr bool parse_unit(const uint8_t *d, uint32_t len, uint8_t lun, Unit &unit) noexcept {
    if (len < kUnitBytes || d[0] < kUnitBytes || d[1] != kDescUnit || d[2] != lun) return false;
    /* 1: enabled, 2: enabled with host performance booster, which changes nothing for plain commands */
    unit = {d[3] == 1u || d[3] == 2u, d[4], d[5], d[10], d[8], d[6], get64(d + 11)};
    return true;
}

} // namespace malum::ufs
