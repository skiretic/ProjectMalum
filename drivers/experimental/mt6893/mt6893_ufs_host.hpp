// SPDX-License-Identifier: MIT
#pragma once
/* The MT6893's UFS host: which parts must be on before its registers may be touched.
 *
 * The driver continues on the link that Linux left (HS gear 4, 2 lanes) if it can, and changes no clock, reset, PHY or link
 * setting then. Linux's normal kexec path does not leave one: it powers the device down, stops the controller and gates
 * its clocks, and an access would then hang the bus. So the clocks are looked at first, and nothing is touched if one is
 * off. mt6893_ufs_power.hpp can start all of it anew, but only in a build and with a boot-arg that ask for it.
 *
 * Hardware facts from Linux (GPL-2.0): drivers/clk/mediatek/clk-mt6893-infra_ao.c, clk-mt6893-topckgen.c,
 * drivers/ufs/host/ufs-mediatek.h, ufs-mediatek-sip.h. No code taken. */

#include <stdint.h>

namespace malum::mt6893_ufs {

inline constexpr uint64_t kUfsPhys = 0x11270000ULL;
inline constexpr uint32_t kUfsBytes = 0x2300u;
inline constexpr uint32_t kUfsInterrupt = 137u; /* SPI 105, level, active high */
inline constexpr uint64_t kTopckgenPhys = 0x10000000ULL, kInfracfgPhys = 0x10001000ULL;

/* A set bit stops the clock. */
inline constexpr uint32_t kTopUfsMux = 0xD0u, kTopUfsGate = 1u << 23;
inline constexpr uint32_t kInfraGates = 0xACu; /* status */
inline constexpr uint32_t kInfraUfs = 1u << 28, kInfraUnipro = 1u << 11, kInfraMphy = 1u << 13;

/* In the UFS block, behind the standard registers */
inline constexpr uint32_t kRegRefClock = 0x144u; /* bit 0: wanted, bit 1: running */
inline constexpr uint32_t kRegDebugSelect = 0x22C0u, kDebugLink = 0x20u, kRegDebug = 0x22C8u;
inline constexpr uint32_t kLinkUp = 2u, kLinkHibernating = 3u;

/* Null if the UFS block's registers can be read. */
inline constexpr const char *clocks_off(uint32_t top_mux, uint32_t infra_gates) noexcept {
    if ((top_mux & kTopUfsGate) != 0u) return "the UFS clock is off";
    if ((infra_gates & (kInfraUfs | kInfraUnipro | kInfraMphy)) != 0u) return "a UFS clock gate is closed";
    return nullptr;
}

/* Null if the link that Linux left can be used. */
inline constexpr const char *link_unusable(uint32_t hce, uint32_t hcs, uint32_t ref_clock,
                                           uint32_t debug) noexcept {
    if ((hce & 1u) == 0u) return "the controller is off: Linux has shut it down";
    if ((hcs & 1u) == 0u) return "no device on the link";
    if ((ref_clock & 3u) != 3u) return "the device's reference clock is off";
    if ((debug >> 28) == kLinkHibernating) return "the link is hibernating: Linux was not told to hold it";
    if ((debug >> 28) != kLinkUp) return "the link is not up";
    return nullptr;
}

} // namespace malum::mt6893_ufs
