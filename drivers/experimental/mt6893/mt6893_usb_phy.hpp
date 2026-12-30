// SPDX-License-Identifier: MIT
#pragma once
/* What the MT6893's USB 2.0 PHY needs after a start without Linux: its supplies and its settings (mt6893_usb.cpp). Pure, so
 * that tests/mt6893_usb_phy_test.cpp can check it on a Mac.
 *
 * Register facts from Linux (GPL-2.0): drivers/phy/mediatek/phy-mtk-tphy.c. Not in mainline, but from a patch for another device with
 * this chip, after the vendor's mtk-phy-asic.h: 0xB04 (U3D_USB30_PHYA_REG1, bit 29 RG_SSUSB_VUSB09_ON) and the forced session, bits 10,
 * 12 and 13 of 0x36C. Supplies: include/linux/mfd/mt6359p/registers.h (MT6359P_LDO_VUSB, _VA12 and _VA09, each _CON0 and _MON).
 * Eye and disconnect level: that device's tree. No code taken.
 *
 * The first bootloader has used the port itself and leaves the PHY as a device's. One value is the chip's own and stays as it is
 * found: the bias current, which the PHY loads from its fuses at each start. */

#include <stddef.h>
#include <stdint.h>

namespace malum::mt6893_usb {

inline constexpr uint64_t kPhyBlockPhys = 0x11E40000ULL; /* the whole T-PHY, for the analog part's register */
inline constexpr size_t kPhyBlockBytes = 0x1000u;

struct PhyField {
    uint32_t reg, mask, value;
};
inline constexpr PhyField kPhyFields[] = {
    /* The USB function, not the UART behind the same pins, and nothing forced: suspend, transceiver, data, pull-downs. */
    {0x368u, 1u << 26 | 1u << 23 | 0x1Fu << 17 | 0xFu << 10 | 0xF4u, 0u},
    /* No UART. A session with VBUS, whatever the pad says, which this board does not connect; the host's role. */
    {0x36Cu, 1u << 16 | 1u << 13 | 1u << 12 | 1u << 10 | 1u << 9 | 1u << 5 | 1u << 4 | 1u << 2 | 1u << 1,
     1u << 13 | 1u << 12 | 1u << 10 | 1u << 9 | 1u << 5 | 1u << 2},
    {0x300u, 1u << 5, 1u << 5}, /* bias on */
    /* None of the bias for a USB 3 PHY. The slew rate is what Linux measured on one device, and may differ on others; the
     * bootloader leaves 1. */
    {0x314u, 1u << 11 | 7u << 12, 4u << 12},
    {0x320u, 3u << 8, 0u}, /* the pins are not GPIOs */
    /* Charger detection off; squelch 2, disconnect 7, VBUS comparator on. */
    {0x318u, 1u << 23 | 1u << 20 | 0xFFu, 1u << 20 | 7u << 4 | 2u},
    /* The eye: voltage and termination. Stock Android has 6 and 6. These are what our Linux uses, from another device with this
     * chip, and all that has run here: hub, keyboard and disk worked with them. Nobody has compared the two. */
    {0x304u, 7u << 12 | 7u << 8, 4u << 12 | 4u << 8},
    {0xB04u, 1u << 29, 1u << 29}, /* the 0.9 V supply is there */
};

/* Writes only what differs. How many registers did; `write` false: only counts. */
template <class Registers> uint32_t set_up_phy(const Registers &phy, bool write) noexcept {
    uint32_t different = 0u;
    for (const PhyField &f : kPhyFields) {
        const uint32_t now = phy.rd32(f.reg);
        if ((now & f.mask) == f.value) continue;
        ++different;
        if (write) phy.wr32(f.reg, (now & ~f.mask) | f.value);
    }
    return different;
}

/* The PHY's supplies in the MT6359P: 3.0 V, 1.2 V and 0.9 V. Nobody has seen one of them off. Bit 0 of `control` switches on, bit 0
 * of `state` says that it is, whoever asked for it. */
struct PhySupply {
    const char *name;
    uint16_t control, state;
};
inline constexpr PhySupply kPhySupplies[] = {
    {"VUSB", 0x1D08u, 0x1D0Cu}, {"VA12", 0x1C64u, 0x1C68u}, {"VA09", 0x1C40u, 0x1C44u}};

/* Bits of the supplies that are off, one for each; ~0 if the power chip does not answer. `write`: switches them on. */
template <class Pmic> uint32_t check_phy_supplies(Pmic &pmic, bool write) noexcept {
    uint32_t off = 0u, bit = 1u;
    for (const PhySupply &s : kPhySupplies) {
        uint16_t state = 0u;
        if (!pmic.read(s.state, state)) return ~0u;
        if ((state & 1u) == 0u) {
            off |= bit;
            if (write && !pmic.update(s.control, 1u, 1u)) return ~0u;
        }
        bit <<= 1;
    }
    return off;
}

} // namespace malum::mt6893_usb
