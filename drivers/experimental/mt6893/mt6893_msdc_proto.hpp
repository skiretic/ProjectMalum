// SPDX-License-Identifier: MIT
#pragma once
/* Pure, host-testable MT6893 MSDC1 (microSD) helpers: register map, command word, clock divider, DMA descriptors.
 *
 * Register offsets, field positions and descriptor layout are hardware facts from Linux's
 * drivers/mmc/host/mtk-sd.c (GPL-2.0-only; MT8183 generation: 12-bit divider, 36-bit DMA, separate top pad block) and the
 * MT6893 device tree: MSDC1 at 0x11240000, its top pad block at 0x11e10000, GIC SPI 103.
 * R2/CSD/CID decoding and request range checks are shared with sd_csd.hpp: both controllers return
 * the 136-bit response as bits [31:0]..[127:96] in RESP0..RESP3.
 *
 * choose_delay() picks by the same rule as mtk-sd.c. To be rewritten from the facts alone. */

#include <stddef.h>
#include <stdint.h>

namespace malum::mt6893_msdc {

inline constexpr uint64_t kMsdcPhys = 0x11240000ULL;
inline constexpr uint64_t kMsdcTopPhys = 0x11E10000ULL;
inline constexpr size_t kMsdcSize = 0x1000u;
inline constexpr uint32_t kBlockSize = 512u;
inline constexpr uint32_t kMaxChunkBlocks = 1024u; /* 512 KiB: one buffer descriptor */

/* Register offsets */
inline constexpr uint32_t kRegCfg = 0x000u;
inline constexpr uint32_t kRegIocon = 0x004u;
inline constexpr uint32_t kRegPs = 0x008u;
inline constexpr uint32_t kRegInt = 0x00Cu;
inline constexpr uint32_t kRegIntEn = 0x010u;
inline constexpr uint32_t kRegFifoCs = 0x014u;
inline constexpr uint32_t kRegSdcCfg = 0x030u;
inline constexpr uint32_t kRegSdcCmd = 0x034u;
inline constexpr uint32_t kRegSdcArg = 0x038u;
inline constexpr uint32_t kRegSdcSts = 0x03Cu;
inline constexpr uint32_t kRegResp0 = 0x040u;
inline constexpr uint32_t kRegBlkNum = 0x050u;
inline constexpr uint32_t kRegAdvCfg0 = 0x064u;
inline constexpr uint32_t kRegDmaSaHigh = 0x08Cu;
inline constexpr uint32_t kRegDmaSa = 0x090u;
inline constexpr uint32_t kRegDmaCtrl = 0x098u;
inline constexpr uint32_t kRegDmaCfg = 0x09Cu;
inline constexpr uint32_t kRegPatch0 = 0x0B0u;
inline constexpr uint32_t kRegPatch1 = 0x0B4u;
inline constexpr uint32_t kRegPatch2 = 0x0B8u;
inline constexpr uint32_t kRegEmmc50Cfg0 = 0x208u;
inline constexpr uint32_t kRegEmmc50Cfg2 = 0x21Cu;
inline constexpr uint32_t kRegFifoCfg = 0x228u;
inline constexpr uint32_t kTopControl = 0x000u;
inline constexpr uint32_t kTopCmd = 0x004u;

/* MSDC_CFG */
inline constexpr uint32_t kCfgSdMode = 1u << 0;
inline constexpr uint32_t kCfgClockOn = 1u << 1; /* CKPDN: 1 = free-running card clock */
inline constexpr uint32_t kCfgReset = 1u << 2;
inline constexpr uint32_t kCfgPio = 1u << 3;
inline constexpr uint32_t kCfgClockStable = 1u << 7;
inline constexpr uint32_t kCfgDivShift = 8u;
inline constexpr uint32_t kCfgDivMax = 0xFFFu;
inline constexpr uint32_t kCfgModeMask = 3u << 20; /* 0 = SDR with divider */
inline constexpr uint32_t kCfgModeFull = 1u << 20; /* no divider: the source clock itself */
inline constexpr uint32_t kCfgModeDdr = 2u << 20;  /* with divider 0: source / 4, data on both edges */
inline constexpr uint32_t kCfgHs400 = 1u << 22;

/* MSDC_PS */
inline constexpr uint32_t kPsCardDetectEn = 1u << 0;
inline constexpr uint32_t kPsDat0 = 1u << 16;

/* MSDC_INT, write 1 to clear */
inline constexpr uint32_t kIntCmdReady = 1u << 8;
inline constexpr uint32_t kIntCmdTimeout = 1u << 9;
inline constexpr uint32_t kIntRespCrc = 1u << 10;
inline constexpr uint32_t kIntXferDone = 1u << 12;
inline constexpr uint32_t kIntDataTimeout = 1u << 14;
inline constexpr uint32_t kIntDataCrc = 1u << 15;
inline constexpr uint32_t kIntBdChecksum = 1u << 17;
inline constexpr uint32_t kIntGpdChecksum = 1u << 18;
inline constexpr uint32_t kIntDmaProtect = 1u << 19;
inline constexpr uint32_t kIntCmdErrors = kIntCmdTimeout | kIntRespCrc;
inline constexpr uint32_t kIntDataErrors =
    kIntDataTimeout | kIntDataCrc | kIntBdChecksum | kIntGpdChecksum | kIntDmaProtect;

/* MSDC_FIFOCS */
inline constexpr uint32_t kFifoCounts = 0x00FF00FFu;
inline constexpr uint32_t kFifoClear = 1u << 31;

/* SDC_CFG */
inline constexpr uint32_t kSdcInsertWakeup = 1u << 1;
/* How long the card may stay busy after a written block, in units of 2^20 card clocks */
inline constexpr uint32_t kSdcWriteTimeoutShift = 2u;
inline constexpr uint32_t kSdcWriteTimeoutMask = 0x1FFFu << kSdcWriteTimeoutShift;
inline constexpr uint32_t kSdcWidthMask = 3u << 16;
inline constexpr uint32_t kSdcWidth4 = 1u << 16;
inline constexpr uint32_t kSdcSdio = 1u << 19;
inline constexpr uint32_t kSdcDataTimeoutMask = 0xFFu << 24;
inline constexpr uint32_t kSdcDataTimeoutShift = 24u; /* units of 2^20 card clocks */

/* SDC_STS */
inline constexpr uint32_t kStsDataBusy = 1u << 0;
inline constexpr uint32_t kStsCmdBusy = 1u << 1;

/* MSDC_DMA_CTRL / MSDC_DMA_CFG */
inline constexpr uint32_t kDmaStart = 1u << 0;
inline constexpr uint32_t kDmaStop = 1u << 1;
inline constexpr uint32_t kDmaDescriptorMode = 1u << 8;
inline constexpr uint32_t kDmaBurstMask = 7u << 12;
inline constexpr uint32_t kDmaBurst64 = 6u << 12;
inline constexpr uint32_t kDmaActive = 1u << 0;
inline constexpr uint32_t kDmaChecksumEn = 1u << 1;

/* Other blocks */
inline constexpr uint32_t kAdvDat1IrqTrigger = 1u << 19;
inline constexpr uint32_t kFifoCfgValidSel = 3u << 24;
inline constexpr uint32_t kEmmc50CrcStatusSel = 1u << 4;
inline constexpr uint32_t kEmmc50AxiLenMask = 0xFu << 24;
inline constexpr uint32_t kTopRxEnhance = 1u << 15;
inline constexpr uint32_t kTopDataDelaySel = 1u << 13;
inline constexpr uint32_t kTopCmdDelaySel = 1u << 11;
/* Receive delay of the data and of the command line, 0 to 31, both the same */
inline constexpr uint32_t kDelaySteps = 32u;
inline constexpr uint32_t top_control(uint32_t delay) noexcept {
    return kTopRxEnhance | kTopDataDelaySel | ((delay & 31u) << 7);
}
inline constexpr uint32_t top_cmd(uint32_t delay) noexcept {
    return kTopCmdDelaySel | ((delay & 31u) << 5);
}

/* Bit n of `good` says that reads work at delay n. The first third of a window that starts at 0, as its real start lies
 * before that; else its middle. False if the largest window has fewer than kDelayWindow steps. */
inline constexpr uint32_t kDelayWindow = 8u;
inline constexpr bool choose_delay(uint32_t good, uint32_t &delay, uint32_t &steps) noexcept {
    steps = 0u;
    uint32_t start = 0u;
    for (uint32_t at = 0u; at < kDelaySteps; ++at) {
        uint32_t len = 0u;
        while (at + len < kDelaySteps && ((good >> (at + len)) & 1u) != 0u)
            ++len;
        if (len > steps) {
            steps = len;
            start = at;
        }
        at += len;
    }
    delay = start == 0u ? steps / 3u : start + steps / 2u;
    return steps >= kDelayWindow;
}

/* How long the data of a transfer takes on the bus */
inline constexpr uint32_t bus_us(uint32_t bytes, uint32_t clock_hz, uint32_t lines, bool ddr) noexcept {
    const uint64_t bits_per_second = static_cast<uint64_t>(clock_hz) * lines * (ddr ? 2u : 1u);
    return bits_per_second ? static_cast<uint32_t>(bytes * 8000000ULL / bits_per_second) : 0u;
}

/* The registers below are what Linux uses for High Speed and for DDR50 alike.
 * PATCH_BIT0: odd byte counts, no command write monitor, done after the descriptor update, clock delay of one
 * stage, longest busy detection delay, CRC phase timeout on writes. */
inline constexpr uint32_t kPatch0 = (1u << 1) | (1u << 2) | (1u << 6) | (1u << 10) | (15u << 18) | (1u << 30);

/* PATCH_BIT1: write CRC and command turnaround 1, stop delay 3, DDR command fix, low-power clock gating and all
 * clock features on. Bit 16 (single bursts) is only allowed with an AXI burst length setting of 0. */
inline constexpr uint32_t patch1(bool axi_len_zero) noexcept {
    return 1u | (1u << 3) | (3u << 8) | (1u << 14) | (axi_len_zero ? 1u << 16 : 0u) | (0x7Fu << 17) |
           (0xFFu << 24);
}

/* PATCH_BIT2 keeps its reset value apart from: response wait 3, asynchronous FIFO path for the response and the
 * write CRC status, and 36-bit DMA addresses. */
inline constexpr uint32_t patch2(uint32_t current) noexcept {
    return (current & ~(1u << 15)) | (3u << 2) | (1u << 28) | (1u << 1);
}

enum class RespType : uint8_t { None = 0u, R1 = 1u, R2 = 2u, R3 = 3u, R1b = 7u }; /* R6 and R7 are R1 */

inline constexpr uint32_t encode_cmd(uint8_t index, RespType resp) noexcept {
    /* stop, or voltage switch */
    const uint32_t special = index == 12u ? 1u << 14 : index == 11u ? 1u << 30 : 0u;
    return (index & 0x3Fu) | (static_cast<uint32_t>(resp) << 7) | special;
}

/* 0 for a shape the controller cannot do: no data, or a block of more than 12 bits. */
inline constexpr uint32_t encode_data_cmd(uint8_t index, bool write, uint32_t block_bytes,
                                          uint32_t blocks) noexcept {
    if (block_bytes == 0u || block_bytes > 0xFFFu || blocks == 0u) return 0u;
    return encode_cmd(index, RespType::R1) | (blocks > 1u ? 1u << 12 : 1u << 11) | (write ? 1u << 13 : 0u) |
           (block_bytes << 16);
}

/* Card clock = source / (4 * div) for div >= 1. (div 0 is source / 2 and is not used here.) */
inline constexpr uint32_t clock_div(uint32_t source_hz, uint32_t max_hz) noexcept {
    if (source_hz == 0u || max_hz == 0u) return kCfgDivMax;
    const uint64_t step = static_cast<uint64_t>(max_hz) * 4u;
    const uint64_t div = (source_hz + step - 1u) / step;
    return div > kCfgDivMax ? kCfgDivMax : static_cast<uint32_t>(div);
}

inline constexpr uint32_t card_hz(uint32_t source_hz, uint32_t div) noexcept {
    return div ? source_hz / (4u * div) : source_hz / 2u;
}

inline constexpr uint32_t cfg_with_div(uint32_t cfg, uint32_t div) noexcept {
    return (cfg & ~((kCfgDivMax << kCfgDivShift) | kCfgModeMask | kCfgHs400)) |
           ((div & kCfgDivMax) << kCfgDivShift);
}

/* One general descriptor that points at one buffer descriptor. The hardware also wants a second, empty general
 * descriptor to follow the first. Each checksum makes its first 16 bytes add up to 0xff. */
struct GeneralDesc {
    uint32_t info, next, ptr, length, arg, block_count, cmd, pad;
};
struct BufferDesc {
    uint32_t info, next, ptr, length;
};
static_assert(sizeof(GeneralDesc) == 32u && sizeof(BufferDesc) == 16u);

/* 64-byte spacing: cache maintenance on one never touches another. */
struct alignas(64) DescriptorSet {
    alignas(64) GeneralDesc first;
    alignas(64) GeneralDesc end;
    alignas(64) BufferDesc buffer;
};

inline constexpr uint32_t kGpdHwOwned = 1u << 0;
inline constexpr uint32_t kGpdHasBuffers = 1u << 1;
inline constexpr uint32_t kBdLast = 1u << 0;
inline constexpr uint64_t kDmaLimit = 1ULL << 36;

inline constexpr uint32_t address_low(uint64_t pa) noexcept {
    return static_cast<uint32_t>(pa);
}
inline constexpr uint32_t address_high(uint64_t pa) noexcept {
    return static_cast<uint32_t>(pa >> 32) & 0xFu;
}

inline constexpr uint32_t byte_sum(uint32_t v) noexcept {
    return (v & 0xFFu) + ((v >> 8) & 0xFFu) + ((v >> 16) & 0xFFu) + (v >> 24);
}

inline constexpr uint32_t with_checksum(uint32_t info, uint32_t a, uint32_t b, uint32_t c) noexcept {
    const uint32_t sum = byte_sum(info) + byte_sum(a) + byte_sum(b) + byte_sum(c);
    return info | ((0xFFu - (sum & 0xFFu)) << 8);
}

/* `set_pa` is where the controller sees `set`. False if anything is out of its 36-bit reach or misaligned. */
inline bool build_descriptors(DescriptorSet &set, uint64_t set_pa, uint64_t data_pa,
                              uint32_t data_bytes) noexcept {
    if (data_bytes == 0u || data_bytes > kMaxChunkBlocks * kBlockSize) return false;
    if ((set_pa & 63u) != 0u || (data_pa & 63u) != 0u) return false;
    if (set_pa >= kDmaLimit - sizeof(set) || data_pa >= kDmaLimit - data_bytes) return false;

    const uint64_t end_pa = set_pa + offsetof(DescriptorSet, end);
    const uint64_t buffer_pa = set_pa + offsetof(DescriptorSet, buffer);
    set.end = {};
    set.buffer = {kBdLast | (address_high(data_pa) << 28), 0u, address_low(data_pa), data_bytes};
    set.buffer.info = with_checksum(set.buffer.info, 0u, set.buffer.ptr, set.buffer.length);
    set.first = {};
    set.first.next = address_low(end_pa);
    set.first.ptr = address_low(buffer_pa);
    set.first.info = with_checksum(kGpdHwOwned | kGpdHasBuffers | (address_high(end_pa) << 24) |
                                       (address_high(buffer_pa) << 28),
                                   set.first.next, set.first.ptr, 0u);
    return true;
}

/* The value of malum_sd_check, "LBA:COUNT,LBA:COUNT,...", in decimal, or null. */
inline constexpr const char *check_list(const char *args, const char *name = "malum_sd_check=") noexcept {
    while (args && *args) {
        if (*args == ' ' || *args == '\t') {
            ++args;
            continue;
        }
        uint32_t i = 0u;
        while (name[i] && args[i] == name[i])
            ++i;
        if (!name[i]) return args + i;
        while (*args && *args != ' ' && *args != '\t')
            ++args;
    }
    return nullptr;
}

/* Take the next range off the list. False at its end or at anything that is not a range on the card. */
inline constexpr bool next_check(const char *&list, uint64_t card_blocks, uint64_t &lba,
                                 uint64_t &count) noexcept {
    uint64_t *const out[2] = {&lba, &count};
    for (uint32_t i = 0u; i < 2u; ++i) {
        uint32_t digits = 0u;
        for (*out[i] = 0u; list && *list >= '0' && *list <= '9' && digits < 12u; ++list, ++digits)
            *out[i] = *out[i] * 10u + static_cast<uint64_t>(*list - '0');
        if (digits == 0u || (i == 0u && *list != ':')) return false;
        if (i == 0u || *list == ',') ++list;
    }
    return count != 0u && lba < card_blocks && count <= card_blocks - lba;
}

/* SD card status (R1) */
inline constexpr uint32_t kR1DamagedCommand = 1u << 23; /* the command before this one had a wrong CRC */
inline constexpr uint32_t kR1Errors = 0xFDF90000u;      /* every error bit except CARD_IS_LOCKED (25) */
inline constexpr uint32_t kR1Ready = 1u << 8;
inline constexpr uint32_t kR1StateTran = 4u;
inline constexpr uint32_t kR1StateData = 5u;    /* sending, until CMD12 */
inline constexpr uint32_t kR1StateReceive = 6u; /* waiting for blocks, until CMD12 */
inline constexpr uint32_t kR1StateProgram = 7u; /* storing them */
inline constexpr uint32_t r1_state(uint32_t status) noexcept {
    return (status >> 9) & 0xFu;
}
inline constexpr bool r1_write_finished(uint32_t status) noexcept {
    return (status & kR1Ready) != 0u && r1_state(status) == kR1StateTran;
}

} // namespace malum::mt6893_msdc
