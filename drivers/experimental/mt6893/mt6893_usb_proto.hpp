// SPDX-License-Identifier: MIT
#pragma once
/* Pure, host-testable register helpers of the MT6893 USB port (mt6893_usb.cpp).
 *
 * Hardware facts from Linux (GPL-2.0): drivers/usb/mtu3/mtu3_hw_regs.h, mtu3_dr.c and mtu3_host.c,
 * drivers/usb/host/xhci-mtk.c and xhci-mtk-sch.c (the periodic endpoints' plan), drivers/phy/mediatek/phy-mtk-tphy.c,
 * drivers/clk/mediatek/clk-mt6893-{infra_ao,topckgen}.c and the MT6893 device tree, whose register sizes these are.
 * No code taken.
 */

#include <stddef.h>
#include <stdint.h>

#include "../../../boards/experimental/retroid-pocket-4-pro/boot/ram.h"

namespace malum::mt6893_usb {

inline constexpr uint64_t kXhciPhys = 0x11200000ULL; /* one USB 2.0 port, xHCI 1.1, 64-bit addresses */
inline constexpr uint32_t kXhciInterrupt = 32u + 97u;
inline constexpr size_t kXhciBytes = 0x1000u;
inline constexpr uint64_t kDevicePhys = 0x11201000ULL; /* the device controller, mtu3 */
inline constexpr size_t kDeviceBytes = 0x2E00u;
inline constexpr uint64_t kIppcPhys = 0x11203E00ULL; /* power and port control of both controllers */
inline constexpr size_t kIppcBytes = 0x100u;
inline constexpr uint64_t kPhyPhys = 0x11E40300ULL; /* T-PHY version 2: common bank of the USB 2.0 PHY */
inline constexpr size_t kPhyBytes = 0x100u;

/* infracfg_ao: a 1 in the status register means stopped. */
inline constexpr uint32_t kGateRun = 0xA8u;
inline constexpr uint32_t kGateStatus = 0xACu;
inline constexpr uint32_t kGateBits = (1u << 1) | (1u << 31); /* reference clock, xHCI clock */

/* topckgen multiplexers: usb_sel and ssusb_xhci_sel. A set gate bit stops the clock. */
struct MuxGate {
    uint32_t value, clear, gate, update_bit;
};
inline constexpr uint32_t kMuxUpdate = 0x008u;
inline constexpr MuxGate kMuxes[] = {{0x0A0u, 0x0A8u, 1u << 31, 1u << 8}, {0x0B0u, 0x0B8u, 1u << 7, 1u << 9}};

/* IPPC */
inline constexpr uint32_t kIppcReset = 0x00u;     /* bit 0 holds both controllers in reset */
inline constexpr uint32_t kIppcHostPower = 0x04u; /* bit 0 = powered down */
inline constexpr uint32_t kIppcStatus1 = 0x10u;
inline constexpr uint32_t kIppcStatus2 = 0x14u;
inline constexpr uint32_t kIppcPort = 0x50u;
inline constexpr uint32_t kHostPoweredDown = 1u << 0;
inline constexpr uint32_t kStatus1Ready =
    (1u << 0) | (1u << 8) | (1u << 10) | (1u << 11); /* PLL and resets */
inline constexpr uint32_t kStatus2Ready = 1u << 0;
inline constexpr uint32_t kPortOff = (1u << 0) | (1u << 1); /* disabled, powered down */
inline constexpr uint32_t kPortHost = (1u << 2) | (1u << 9);
inline constexpr uint32_t kPortForceId = 1u << 11;
inline constexpr uint32_t kPortIdIsDevice = 1u << 12;

inline constexpr bool port_is_host(uint32_t port) noexcept {
    return (port & (kPortOff | kPortHost | kPortForceId | kPortIdIsDevice)) == (kPortHost | kPortForceId);
}
/* Linux switches the port off first, then on in its new role. */
inline constexpr uint32_t port_off(uint32_t port) noexcept {
    return ((port | kPortForceId) & ~kPortIdIsDevice) | kPortOff;
}
inline constexpr uint32_t port_host(uint32_t port) noexcept {
    return (port_off(port) & ~kPortOff) | kPortHost;
}

/* Device controller: Linux sets the session and connect bits for the host role too. */
inline constexpr uint32_t kDevicePower = 0x2404u;
inline constexpr uint32_t kDeviceConnect = 1u << 6;
inline constexpr uint32_t kDeviceControl = 0x240Cu;
inline constexpr uint32_t kDeviceSession = 1u << 0;

/* PHY */
inline constexpr uint32_t kPhyRole = 0x6Cu;
inline constexpr uint32_t kPhyForceId = 1u << 9;
inline constexpr uint32_t kPhyIdIsDevice = 1u << 1;
inline constexpr bool phy_is_host(uint32_t role) noexcept {
    return (role & (kPhyForceId | kPhyIdIsDevice)) == kPhyForceId;
}
inline constexpr uint32_t phy_host(uint32_t role) noexcept {
    return (role | kPhyForceId) & ~kPhyIdIsDevice;
}

/* GICv3 distributor */
inline constexpr uint64_t kGicdPhys = 0x0C000000ULL;
inline constexpr uint32_t kGicdEnabled = 0x100u;
inline constexpr uint32_t kGicdPending = 0x200u; /* writing 1 makes an interrupt pending */
inline constexpr uint32_t gicd_word(uint32_t base, uint32_t interrupt) noexcept {
    return base + (interrupt / 32u) * 4u;
}
inline constexpr uint32_t gicd_bit(uint32_t interrupt) noexcept {
    return 1u << (interrupt % 32u);
}
inline constexpr uint32_t gicd_route(uint32_t interrupt) noexcept {
    return 0x6000u + interrupt * 8u;
}

/* Periodic endpoints. This controller does not plan them itself: it takes the plan from two endpoint context words
 * that the xHCI specification reserves. Linux fills them for every such endpoint, Apple's driver leaves them 0.
 *   word 5: packets per microframe (6:0), complete-splits (10:8), burst mode (11)
 *   word 6: first microframe (13:0), repeat (30:16)
 * Bulk and control endpoints need no plan. */
struct PeriodicPlan {
    uint32_t word5, word6;
};
inline constexpr uint32_t kPlanWord5 = 5u, kPlanWord6 = 6u;
inline constexpr uint32_t kMaxPeriod = 64u; /* microframes that the controller plans */
inline constexpr uint32_t kSplitPayload =
    188u; /* full-speed bytes in a microframe, USB 2.0 section 11.18.1 */

/* `sequence` counts the endpoints planned so far and spreads them over the period: a high-speed one gets the next
 * microframe, one behind a hub's transaction translator one of the first four of a frame, the next frame after every
 * fourth. It does not add up bandwidth: a dozen full-speed interrupt endpoints fit, but nothing refuses more, or
 * isochronous streams that do not fit together. False: not a periodic endpoint. */
inline constexpr bool plan_periodic(const uint32_t *slot, const uint32_t *endpoint, uint32_t sequence,
                                    PeriodicPlan &plan) noexcept {
    const uint32_t type =
        (endpoint[1] >> 3) & 7u; /* 1 isochronous out, 3 interrupt out, 5 and 7 the same in */
    if ((type & 1u) == 0u) return false;
    const uint32_t speed = (slot[0] >> 20) & 0xFu; /* 1 full, 2 low, 3 high */
    const uint32_t interval = (endpoint[0] >> 16) & 0xFFu;
    const uint32_t period = interval >= 6u ? kMaxPeriod : 1u << interval;
    const uint32_t packet = endpoint[1] >> 16, burst = (endpoint[1] >> 8) & 0xFFu;
    if (speed == 3u) {
        plan = {(burst + 1u) & 0x7Fu, sequence % period};
        return true;
    }
    if ((slot[2] & 0xFFu) == 0u) { /* not behind a high-speed hub: straight on the root port */
        plan = {1u, 0u};
        return true;
    }
    uint32_t splits = packet <= kSplitPayload ? 1u : (packet + kSplitPayload - 1u) / kSplitPayload;
    uint32_t start = 0u;
    if (type != 1u) {
        /* The start-split, an idle microframe, then the complete-splits. The needed ones must end in this frame, and
         * there are two spare ones, or one if the last needed one is the frame's last. */
        const uint32_t starts = splits <= 3u ? 4u : 7u - splits;
        start = sequence % starts;
        splits += start + 1u + splits == 7u ? 1u : 2u;
        if (splits > 7u) splits = 7u;
    }
    const uint32_t frames = period / 8u;
    if (frames > 1u) start += 8u * ((sequence / 4u) % frames);
    plan = {1u | (splits << 8), start};
    return true;
}

/* malum_usb=. `parse` is PE_parse_boot_argn, which stores a number as a binary integer, not as text. */
enum class UsbMode : uint8_t { On, Off, Polled, NoPlan };
template <class Parse> UsbMode usb_mode(Parse &&parse) noexcept {
    uint32_t number = ~0u; /* text that is empty or short changes only some of its bytes */
    if (parse("malum_usb", &number, static_cast<int>(sizeof(number))) && number == 0u) return UsbMode::Off;
    char text[16] = {};
    if (!parse("malum_usb", text, static_cast<int>(sizeof(text) - 1u))) return UsbMode::On;
    const auto is = [&](const char *word) {
        uint32_t i = 0u;
        while (word[i] != 0 && text[i] == word[i])
            ++i;
        return word[i] == 0 && text[i] == 0;
    };
    return is("poll") ? UsbMode::Polled : is("noplan") ? UsbMode::NoPlan : UsbMode::On;
}

/* The RAM that pack.py gives macOS lies in here, without the firmware's holes. */
inline constexpr bool dma_in_ram(uint64_t pa, uint64_t len) noexcept {
    if (pa < RAM_BASE || pa >= RAM_END || len > RAM_END - pa) return false;
#define MALUM_HOLE(from, to)                                                                                 \
    if (pa < (to) && pa + len > (from)) return false;
    RAM_HOLES(MALUM_HOLE)
#undef MALUM_HOLE
    return true;
}

} // namespace malum::mt6893_usb
