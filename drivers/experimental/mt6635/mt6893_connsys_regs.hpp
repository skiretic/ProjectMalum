// SPDX-License-Identifier: MIT
#pragma once
/* Registers of the MT6893's radio subsystem ("connsys": conn_infra, the Wi-Fi and the Bluetooth part) that this port
 * uses. Physical addresses, 32-bit accesses. An access to 0x18000000..0x18ffffff may hang the bus unless the subsystem
 * is powered and its bus is open: mt6893_connsys.hpp checks that with registers outside that range.
 *
 * From Linux (GPL-2.0): drivers/misc/mediatek/connectivity/conninfra/platform/mt6893/mt6893_pos.c, the vendor's, not
 * in mainline. No code taken. */

#include <stdint.h>

namespace malum::mt6893_connsys {

inline constexpr uint32_t bit(unsigned n) noexcept {
    return 1u << n;
}
inline constexpr uint32_t field(uint32_t value, unsigned high, unsigned low) noexcept {
    return value >> low & (0xFFFFFFFFu >> (31u - (high - low)));
}

/* Always readable. */
inline constexpr uint32_t kPowerStatus = 0x1000616Cu; /* [1] powered */
inline constexpr uint32_t kRailMode = 0x10006504u;    /* [0] the power chip follows the clock request */
inline constexpr uint32_t kBusSleepRx = 0x10001724u;  /* [2] closed */
inline constexpr uint32_t kBusSleepTx = 0x10001228u;  /* [13] closed */
inline constexpr uint32_t kHostClock = 0x1020E504u;   /* [0] on */

/* "Host CSR": readable whenever the subsystem is on, also while the rest of it sleeps. */
inline constexpr uint32_t kHostStatus = 0x18060000u;
inline constexpr uint32_t kWifiOwn =
    0x18060010u; /* write 2: driver takes the chip, 1: gives it; [2] firmware has it */
inline constexpr uint32_t kWifiReady = 0x180600F0u;   /* [1:0] 3: the main firmware runs */
inline constexpr uint32_t kSleepStatus = 0x18060184u; /* [5] asleep */
inline constexpr uint32_t kWakeWifi = 0x180601A4u;
inline constexpr uint32_t kMcuState = 0x18060260u;

/* conn_infra, only while awake. */
inline constexpr uint32_t kInfraId = 0x18001000u;
inline constexpr uint32_t kInfraIdValue = 0x20010101u;
inline constexpr uint32_t kDeadRead = 0xDEADFEEDu; /* what a failed read may return */

/* The two host DMA engines ("WFDMA"). */
inline constexpr uint32_t kDma0 = 0x18024000u;
inline constexpr uint32_t kDma1 = 0x18025000u;
inline constexpr uint32_t kDmaEngines[2] = {kDma0, kDma1};
inline constexpr uint32_t kDmaInterruptStatus = 0x200u;
inline constexpr uint32_t kDmaInterruptEnable = 0x204u;
inline constexpr uint32_t kDmaControl = 0x208u;
inline constexpr uint32_t kDmaResetTx = 0x20Cu;
inline constexpr uint32_t kDmaInterruptClear = 0x22Cu; /* clears the written bits of the enable register */
inline constexpr uint32_t kDmaResetRx = 0x280u;
inline constexpr uint32_t kDmaRxPriority = 0x298u;
inline constexpr uint32_t kDmaTxRing = 0x300u; /* 16 bytes each: base, count, our index, the chip's index */
inline constexpr uint32_t kDmaRxRing = 0x500u;
inline constexpr uint32_t kDmaTxWindow = 0x600u;
inline constexpr uint32_t kDmaRxWindow = 0x680u;
inline constexpr uint32_t kWrapperStatus = 0x18027010u;
inline constexpr uint32_t kWrapperAxi = 0x18027500u; /* [11] do not check the bus id */
inline constexpr uint32_t kRingsAlive =
    0x18402120u; /* [1] we set it; a chip that lost its rings has cleared it */

/* kDmaControl */
inline constexpr uint32_t kTxOn = bit(0), kTxBusy = bit(1), kRxOn = bit(2), kRxBusy = bit(3);
inline constexpr uint32_t kBurst = 3u << 4, kWriteBackDone = bit(6), kLittleEndian = bit(12),
                          kChainWindows = bit(15);
inline constexpr uint32_t kOmitRxInfoPrefetch = bit(21), kAddress36 = bit(26), kOmitRxInfo = bit(27);
inline constexpr uint32_t kOmitTxInfo = bit(28), kClockAlwaysOn = bit(30);

/* Memory outside macOS's RAM that the subsystem and its DMA use; the Linux device tree reserves both ranges. */
inline constexpr uint32_t kFirmwareMemory = 0x8FB00000u, kFirmwareMemoryBytes = 0x450000u;
inline constexpr uint32_t kDmaMemory = 0xBC000000u, kDmaMemoryBytes = 0xF20000u;

} // namespace malum::mt6893_connsys
