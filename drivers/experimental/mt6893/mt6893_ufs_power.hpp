// SPDX-License-Identifier: MIT
#pragma once
/* Cold start of the MT6893's UFS host: everything around the standard controller. Clocks, the M-PHY, the reference clock,
 * and the resets of the device and the host. No kernel dependencies; tests/mt6893_ufs_driver.cpp runs it against a model.
 * On the device it has started the link in the slow mode and in gear 4 with two lanes; a restart after an error has run only in
 * the tests.
 *
 * What stays as it is: the source of the UFS clock (the boot loader chose it), and the supplies (always on).
 *
 * The firmware of this machine knows only some of the operations that Linux asks for. The ones for the SRAM's supply and
 * for saving and restoring the M-PHY's settings return -2 and do nothing, and Linux ignores that. They are still called,
 * as Linux does, so "the firmware refused" is expected for 0x20 and 0x100. The PHY must work with what its reset and
 * wake_phy() leave. A refused reset of the device is different: without it the start is not safe, and ends.
 *
 * Io: rd(block, offset), wr(block, offset, value), firmware(operation, a, b) (the call to TF-A, 0 is success), now_us(),
 * pause(us), nap(ms), note(text, a, b).
 *
 * From Linux: drivers/phy/mediatek/phy-mtk-ufs.c, drivers/ufs/host/ufs-mediatek.c (GPL-2.0),
 * drivers/ufs/core/ufshcd.c (GPL-2.0-or-later). wake_phy(), reset_all(), start_ref_clock(), before_link() and
 * after_link() follow these files step by step. To be rewritten from the facts alone. */

#include "mt6893_ufs_host.hpp"
#include "ufs_proto.hpp"

namespace malum::mt6893_ufs {

enum class Block : uint8_t { Ufs, Topckgen, Infracfg, Phy };

inline constexpr uint64_t kPhyPhys = 0x11FA0000ULL;
inline constexpr uint32_t kPhyBytes = 0xC000u;

/* Writing a bit to one of these sets or clears it, so other drivers' bits are safe. */
inline constexpr uint32_t kTopUfsMuxClear = 0xD8u, kInfraGatesClear = 0xA8u;
struct Reset {
    uint32_t assert_at, bit; /* released by the same bit, 4 bytes on */
};
inline constexpr Reset kResetHci = {0x130u, 1u << 15}, kResetUnipro = {0x140u, 1u << 7},
                       kResetPhy = {0x140u, 1u << 9}, kResetCrypto = {0x150u, 1u << 21};

inline constexpr uint32_t kRegControl = 0x140u, kControlEarlyClockGating = 1u << 7;
inline constexpr uint32_t kRefClockWanted = 1u, kRefClockRunning = 2u;

/* TF-A's SiP service for UFS */
inline constexpr uint64_t kFirmwareUfs = 0xC2000276ULL;
inline constexpr uint64_t kFwDeviceReset = 0x02u, /* the level of the device's reset pin, active low */
    kFwRefClock = 0x08u,                          /* on or off, 0 before and 1 after */
    kFwSram = 0x20u, kFwPhy = 0x100u, kFwPhyRestore = 1u;

template <class Io> bool firmware_call(Io &io, uint64_t operation, uint64_t a, uint64_t b = 0u) noexcept {
    const uint64_t result = io.firmware(operation, a, b);
    if (result != 0u) io.note("the firmware refused (operation, result)", operation, result);
    return result == 0u;
}

template <class Io> bool start_clocks(Io &io) noexcept {
    constexpr uint32_t gates = kInfraUfs | kInfraUnipro | kInfraMphy;
    const uint32_t mux = io.rd(Block::Topckgen, kTopUfsMux), closed = io.rd(Block::Infracfg, kInfraGates);
    if ((mux & kTopUfsGate) != 0u) io.wr(Block::Topckgen, kTopUfsMuxClear, kTopUfsGate);
    if ((closed & gates) != 0u) io.wr(Block::Infracfg, kInfraGatesClear, closed & gates);
    io.pause(10u);
    return !clocks_off(io.rd(Block::Topckgen, kTopUfsMux), io.rd(Block::Infracfg, kInfraGates));
}

/* A block whose signals software can force. Back to the hardware's control: first the value that it will have, then the
 * end of the force. In this order, since the supplies come before the isolation ends. */
template <class Io> void wake_phy(Io &io) noexcept {
    const auto release = [&](uint32_t at, uint32_t value, bool on, uint32_t force) {
        const uint32_t v = io.rd(Block::Phy, at);
        io.wr(Block::Phy, at, on ? v | value : v & ~value);
        io.wr(Block::Phy, at, io.rd(Block::Phy, at) & ~force);
    };
    release(0x008Cu, 1u << 11, true, 1u << 10);  /* PLL power */
    release(0x008Cu, 1u << 9, false, 1u << 8);   /* PLL isolation */
    release(0xB044u, 1u << 18, true, 1u << 17);  /* clock recovery power */
    release(0xB044u, 1u << 20, false, 1u << 19); /* and isolation */
    release(0xA0ACu, 1u << 1, true, 1u << 0);    /* squelch detector */
    io.pause(1u);
    release(0xA09Cu, 0u, true, 1u << 18); /* the receiver's lines no longer floating */
}

template <class Io> bool start_ref_clock(Io &io) noexcept {
    const auto running = [&] {
        constexpr uint32_t both = kRefClockWanted | kRefClockRunning;
        return (io.rd(Block::Ufs, kRegRefClock) & both) == both;
    };
    if (running()) return true;
    (void)firmware_call(io, kFwRefClock, 1u, 0u);
    io.wr(Block::Ufs, kRegRefClock, kRefClockWanted);
    const uint64_t start = io.now_us();
    while (!running()) {
        if (io.now_us() - start > 3000u) {
            (void)firmware_call(io, kFwRefClock, 0u, 1u);
            io.note("the reference clock does not start", io.rd(Block::Ufs, kRegRefClock), 0u);
            return false;
        }
        io.pause(10u);
    }
    io.pause(32u);
    (void)firmware_call(io, kFwRefClock, 1u, 1u);
    return true;
}

/* What the registers around the link hold. The clocks have to run. */
template <class Io> void show_state(Io &io, const char *when) noexcept {
    const uint32_t enabled = io.rd(Block::Ufs, ufs::kRegHce);
    io.note(when, enabled, io.rd(Block::Ufs, ufs::kRegHcs));
    io.note("  clock, gates", io.rd(Block::Topckgen, kTopUfsMux), io.rd(Block::Infracfg, kInfraGates));
    io.note("  interrupt status, vendor's control", io.rd(Block::Ufs, ufs::kRegIs),
            io.rd(Block::Ufs, kRegControl));
    uint32_t link = 0u;
    if ((enabled & 1u) != 0u) {
        io.wr(Block::Ufs, kRegDebugSelect, kDebugLink);
        link = io.rd(Block::Ufs, kRegDebug);
    }
    io.note("  reference clock, link", io.rd(Block::Ufs, kRegRefClock), link);
    io.note("  M-PHY PLL, clock recovery", io.rd(Block::Phy, 0x008Cu), io.rd(Block::Phy, 0xB044u));
    io.note("  M-PHY squelch, receiver", io.rd(Block::Phy, 0xA0ACu), io.rd(Block::Phy, 0xA09Cu));
    io.nap(50u); /* the console is written by another thread, and the next step may be the last */
}

/* From whatever Linux left to a host whose registers answer, with the controller off. */
template <class Io> bool power_on(Io &io) noexcept {
    if (!start_clocks(io)) return false;
    (void)firmware_call(io, kFwSram, 1u); /* -2 here */
    io.wr(Block::Ufs, ufs::kRegIe, 0u);
    io.wr(Block::Ufs, ufs::kRegHce, 0u);
    const uint64_t start = io.now_us();
    while ((io.rd(Block::Ufs, ufs::kRegHce) & 1u) != 0u) {
        if (io.now_us() - start > 100000u) return false;
        io.pause(10u);
    }
    wake_phy(io);
    return start_ref_clock(io);
}

/* The controller is off. Resets the device, which loses its write cache, and the host. */
template <class Io> bool reset_all(Io &io) noexcept {
    const auto assert_reset = [&](const Reset &r) { io.wr(Block::Infracfg, r.assert_at, r.bit); };
    const auto release = [&](const Reset &r) { io.wr(Block::Infracfg, r.assert_at + 4u, r.bit); };
    show_state(io, "before the resets (enable, status)");
    if (!firmware_call(io, kFwDeviceReset, 0u)) return false;
    io.pause(20u); /* it needs 1 us */
    if (!firmware_call(io, kFwDeviceReset, 1u)) return false;
    io.note("the firmware accepted the device's reset (results)", 0u, 0u);
    io.nap(15u);
    assert_reset(kResetHci);
    assert_reset(kResetCrypto);
    assert_reset(kResetUnipro);
    assert_reset(kResetPhy);
    io.pause(100u);
    release(kResetUnipro);
    release(kResetCrypto);
    release(kResetHci);
    release(kResetPhy);
    (void)firmware_call(io, kFwPhy, kFwPhyRestore); /* -2 here */
    wake_phy(io);                                   /* in case the reset leaves a signal forced */
    if (!start_ref_clock(io)) return false;
    io.wr(Block::Ufs, ufs::kRegAhit, 0u);
    /* Without it the host can hang while it is enabled. */
    io.wr(Block::Ufs, kRegControl, io.rd(Block::Ufs, kRegControl) | kControlEarlyClockGating);
    show_state(io, "after the resets (enable, status)");
    return true;
}

template <class Link> bool before_link(Link &link) noexcept {
    uint32_t v = 0u;
    return link.link_set(ufs::kMtkPowerDown, 0u) && link.link_set(ufs::kPaLocalTxLcc, 0u) &&
           link.link_get(ufs::kMtkSavePower, v) &&
           link.link_set(ufs::kMtkSavePower, v & ~(1u << 6)); /* no deep stall */
}

/* Clock gating inside the controller. The link also works without. */
template <class Link> void after_link(Link &link) noexcept {
    uint32_t v = 0u;
    if (link.link_get(ufs::kMtkSavePower, v)) (void)link.link_set(ufs::kMtkSavePower, v | 0xDu);
    if (link.link_get(ufs::kMtkDebugClock, v)) (void)link.link_set(ufs::kMtkDebugClock, v & ~(1u << 5));
}

} // namespace malum::mt6893_ufs
