// SPDX-License-Identifier: MIT
#pragma once
/* The clocks of the MT6893's UFS host, and what the registers around the link hold, for the log. No kernel dependencies;
 * tests/mt6893_ufs_driver.cpp runs it against a model. The start of the link itself is in mt6893_flashlink.hpp.
 *
 * What stays as it is: the source of the UFS clock (the boot loader chose it), and the supplies (always on).
 *
 * Io: rd(block, offset), wr(block, offset, value), pause(us), nap(ms), note(text, a, b).
 *
 * Hardware facts from Linux: drivers/clk/mediatek/clk-mt6893-infra_ao.c, clk-mt6893-topckgen.c,
 * drivers/phy/mediatek/phy-mtk-ufs.c, drivers/ufs/host/ufs-mediatek.h (GPL-2.0). No code taken. */

#include "mt6893_ufs_host.hpp"
#include "ufs_proto.hpp"

namespace malum::mt6893_ufs {

enum class Block : uint8_t { Ufs, Topckgen, Infracfg, Phy };

inline constexpr uint64_t kPhyPhys = 0x11FA0000ULL;
inline constexpr uint32_t kPhyBytes = 0xC000u;

/* Writing a bit to one of these sets or clears it, so other drivers' bits are safe. */
inline constexpr uint32_t kTopUfsMuxClear = 0xD8u, kInfraGatesClear = 0xA8u;
inline constexpr uint32_t kRegControl = 0x140u;         /* the vendor's */
inline constexpr uint64_t kFirmwareUfs = 0xC2000276ULL; /* Trusted Firmware-A's service for UFS */

template <class Io> bool start_clocks(Io &io) noexcept {
    constexpr uint32_t gates = kInfraUfs | kInfraUnipro | kInfraMphy;
    const uint32_t mux = io.rd(Block::Topckgen, kTopUfsMux), closed = io.rd(Block::Infracfg, kInfraGates);
    if ((mux & kTopUfsGate) != 0u) io.wr(Block::Topckgen, kTopUfsMuxClear, kTopUfsGate);
    if ((closed & gates) != 0u) io.wr(Block::Infracfg, kInfraGatesClear, closed & gates);
    io.pause(10u);
    return !clocks_off(io.rd(Block::Topckgen, kTopUfsMux), io.rd(Block::Infracfg, kInfraGates));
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

} // namespace malum::mt6893_ufs
