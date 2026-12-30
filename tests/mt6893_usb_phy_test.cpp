// SPDX-License-Identifier: MIT
/* Host test of mt6893_usb_phy.hpp: which bits of the PHY and of the power chip are written, and when nothing is.
 *
 * Hardware facts: sources in drivers/experimental/mt6893/mt6893_usb_phy.hpp. */
#include <cstdio>
#include <map>

#include "mt6893_pmic.hpp"
#include "mt6893_usb_phy.hpp"
#include "mt6893_usb_proto.hpp"

using namespace malum::mt6893_usb;
namespace pmic = malum::mt6893_pmic;

static int g_failures = 0;
#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                             \
            ++g_failures;                                                                                    \
        }                                                                                                    \
    } while (0)

struct Phy {
    mutable std::map<uint32_t, uint32_t> regs;
    mutable uint32_t writes = 0u;
    uint32_t rd32(uint32_t reg) const { return regs[reg]; }
    void wr32(uint32_t reg, uint32_t value) const {
        ++writes;
        regs[reg] = value;
    }
};
struct Pmic {
    std::map<uint16_t, uint16_t> regs;
    uint32_t writes = 0u;
    bool dead = false;
    bool read(uint16_t reg, uint16_t &value) {
        value = regs[reg];
        return !dead;
    }
    bool update(uint16_t reg, uint16_t mask, uint16_t value) {
        CHECK(pmic::write_allowed(reg, mask, value));
        ++writes;
        regs[reg] = static_cast<uint16_t>((regs[reg] & ~mask) | value);
        return !dead;
    }
};

int main() {
    /* From nothing and from everything: the same settings, and the other bits as they were. */
    for (const uint32_t before : {0u, ~0u, 0xA5A5A5A5u}) {
        Phy phy;
        for (const PhyField &f : kPhyFields) {
            CHECK((f.value & ~f.mask) == 0u && f.reg < kPhyBlockBytes);
            phy.regs[f.reg] = before;
        }
        CHECK(set_up_phy(phy, false) != 0u && phy.writes == 0u);
        CHECK(set_up_phy(phy, true) == phy.writes && phy.writes != 0u);
        for (const PhyField &f : kPhyFields)
            CHECK((phy.regs[f.reg] & f.mask) == f.value && (phy.regs[f.reg] & ~f.mask) == (before & ~f.mask));
        CHECK(phy.regs[0x304u] >> 19 == before >> 19); /* the chip's own bias */
        CHECK((phy.regs[0x314u] >> 12 & 7u) == 4u);
        CHECK(phy_is_host(phy.regs[0x300u + kPhyRole]) && phy.regs.size() == 8u);
        const uint32_t writes = phy.writes;
        CHECK(set_up_phy(phy, true) == 0u && phy.writes == writes); /* a second time there is nothing to do */
    }
    /* What the bootloader leaves, recorded on the device, with an invented bias current in 0x304: the slew rate, the squelch and
     * the role are set, no more. */
    Phy found;
    found.regs = {{0x300u, 0x463C6Eu}, {0x304u, 0x844400u}, {0x314u, 0x40801000u}, {0x318u, 0x900442u},
                  {0x320u, 0x1Au},     {0x368u, 0x2000000u}, {0x36Cu, 0u},          {0xB04u, 0x60000007u}};
    CHECK(set_up_phy(found, true) == 3u && found.regs[0x314u] == 0x40804000u &&
          found.regs[0x318u] == 0x100472u && found.regs[0x36Cu] == 0x3624u && found.regs[0x304u] == 0x844400u);
    /* What the role register reads in Linux as a host. */
    Phy linux_host;
    linux_host.regs[0x36Cu] = 0x3624u;
    (void)set_up_phy(linux_host, true);
    CHECK(linux_host.regs[0x36Cu] == 0x3624u);

    for (uint32_t off = 0u; off < 8u; ++off)
        for (const bool write : {false, true}) {
            Pmic chip;
            uint32_t bit = 1u, count = 0u;
            for (const PhySupply &s : kPhySupplies) {
                chip.regs[s.control] = 0x8000u;
                chip.regs[s.state] = off & bit ? 0x8000u : 0x8001u;
                count += (off & bit) != 0u;
                bit <<= 1;
            }
            CHECK(check_phy_supplies(chip, write) == off && chip.writes == (write ? count : 0u));
            bit = 1u;
            for (const PhySupply &s : kPhySupplies) {
                CHECK(chip.regs[s.control] == (write && (off & bit) ? 0x8001u : 0x8000u));
                bit <<= 1;
            }
        }
    Pmic dead;
    dead.dead = true;
    CHECK(check_phy_supplies(dead, true) == ~0u && dead.writes == 0u);
    /* On is all that the power chip takes. */
    for (const PhySupply &s : kPhySupplies) {
        CHECK(pmic::write_allowed(s.control, 1u, 1u) && !pmic::write_allowed(s.control, 1u, 0u) &&
              !pmic::write_allowed(s.control, 3u, 1u) && !pmic::write_allowed(s.control, 0xFFFFu, 1u) &&
              !pmic::write_allowed(s.state, 1u, 1u));
    }
    if (g_failures == 0) std::puts("mt6893_usb_phy_test: ok");
    return g_failures != 0;
}
