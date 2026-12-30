// SPDX-License-Identifier: MIT
/* What the bootloader leaves: registers of USB, power, clocks, pins, card, UFS and display, as "address value" lines in the log. Only reads. A
 * block whose clock is off hangs the bus when it is read, so its gates are looked at first and a stopped block is left out.
 * Each group is named before it is read: if one hangs, the watchdog resets, and the last line tells which. A data abort ends only
 * its group; what the group held stays taken, so later groups on the same bus may say "no answer". */

namespace {
uint32_t show(uint64_t pa) noexcept {
    const uint32_t v = *reinterpret_cast<volatile uint32_t *>(pa);
    klog("%x %x\n", static_cast<uint32_t>(pa), v);
    return v;
}
uint32_t look(uint64_t pa) noexcept {
    return *reinterpret_cast<volatile uint32_t *>(pa);
}
template <size_t N> void show_all(uint64_t base, const uint16_t (&at)[N]) noexcept {
    for (const uint16_t offset : at)
        (void)show(base + offset);
}
template <typename F> void guarded(F run) noexcept {
    (void)attempt([](void *at) { (*static_cast<F *>(at))(); }, &run); /* stage1_fault() has written it down */
}
template <typename F> void group(uint32_t n, const char *name, F run) noexcept {
    klog("group %u %s\n", n, name);
    guarded(run);
}

void record_display() noexcept {
    group(10u, "display", [&] {
        const uint32_t gates = show(0x14116100ULL), more = show(0x14116110ULL);
        constexpr uint16_t kOvl[] = {0x00C, 0x020, 0x02C},
                           kLayer[] = {0x030, 0x038, 0x03C, 0x040, 0x044, 0x0C0, 0x0C8, 0xF40};
        constexpr uint16_t kRdma[] = {0x00, 0x04, 0x10, 0x14};
        const auto overlay = [&](uint64_t base, uint32_t layers) {
            show_all(base, kOvl);
            for (uint32_t n = 0u; n < layers; ++n)
                show_all(base + n * 0x20u, kLayer);
        };
        if ((gates & (1u << 2)) == 0u) overlay(0x14000000ULL, 4u);
        if ((gates & (1u << 16)) == 0u) overlay(0x14001000ULL, 2u);
        if ((more & (1u << 8)) == 0u) {
            show_all(0x14003000ULL, kRdma);
            kpi_IOSleep(20u);
            (void)show(0x14003004ULL);
        }
    });
    group(11u, "backlight", [&] {
        if ((show(0x100010ACULL) & (1u << 2)) == 0u) {
            (void)show(0x1100E000ULL);
            (void)show(0x1100E01CULL);
        }
    });
}

void byte(mt6893_i2c::Session &bus, uint8_t chip, uint8_t reg) noexcept {
    uint8_t v = 0u;
    if (bus.read(chip, reg, &v, 1u))
        klog("%x.%x %x\n", chip, reg, v);
    else
        klog("%x.%x no answer\n", chip, reg);
}

void record_power_chips() noexcept {
    group(2u, "MT6359", [&] {
        mt6893_pmic::Session chip(100u);
        constexpr uint16_t kRegs[] = {0x0008, 0x1D08, 0x1D0C, 0x1D1A, 0x1C40, 0x1C44, 0x1C64, 0x1C68};
        for (const uint16_t reg : kRegs) {
            uint16_t v = 0u;
            if (chip.read(reg, v))
                klog("%x %x\n", reg, v);
            else
                klog("%x no answer\n", reg);
        }
    });
    group(3u, "MT6360", [&] {
        if (!mt6893_i2c::set_up_bus(mt6893_i2c::Bus::I2c5)) return;
        mt6893_i2c::Session bus(mt6893_i2c::Bus::I2c5, 100u);
        for (uint8_t reg = 0x10u; reg <= 0x1Fu; ++reg)
            if (reg <= 0x15u || reg >= 0x18u) byte(bus, 0x4Eu, reg);
        byte(bus, 0x4Eu, 0x2Eu);
        byte(bus, 0x34u, 0x11u);
        byte(bus, 0x34u, 0x1Du);
        byte(bus, 0x34u, 0x4Au);
    });
}

/* Its clocks run, or why not. Nothing is switched on for this. */
const char *usb_is_off() noexcept {
    if ((look(0x100010ACULL) & (1u << 1 | 1u << 31)) != 0u) return "a gate of the block is closed";
    const uint32_t a = look(0x100000A0ULL), b = look(0x100000B0ULL);
    if ((a & (1u << 31)) != 0u || (b & (1u << 7)) != 0u) return "a multiplexer is closed";
    if (((a >> 24) & 3u) != 0u || (b & 3u) != 0u) {
        const uint32_t pll = look(0x1000C308ULL), power = look(0x1000C314ULL);
        if ((pll & (1u | 1u << 23)) != (1u | 1u << 23) || (power & 3u) != 1u) return "the PLL is off";
    }
    return nullptr;
}

void record_usb() noexcept {
    constexpr uint64_t kPorts = 0x11203E00ULL, kXhci = 0x11200000ULL;
    constexpr uint16_t kPortRegs[] = {0x00, 0x04, 0x08, 0x0C, 0x10, 0x14, 0x18, 0x24,
                                      0x28, 0x30, 0x50, 0x8C, 0x98, 0xA0, 0xA4};
    constexpr uint16_t kPhy[] = {0x004, 0x300, 0x304, 0x308, 0x314, 0x318, 0x320,
                                 0x330, 0x344, 0x360, 0x368, 0x36C, 0x380, 0xB04};
    constexpr uint16_t kDevice[] = {0xC10, 0x2404, 0x240C};
    if (const char *why = usb_is_off()) {
        klog("no groups 4 to 7: %s\n", why);
        return;
    }
    group(4u, "USB ports", [&] { show_all(kPorts, kPortRegs); });
    group(5u, "USB PHY", [&] { show_all(0x11E40000ULL, kPhy); });
    const uint32_t c0 = look(kPorts), c1 = look(kPorts + 0x04u), c2 = look(kPorts + 0x08u);
    const uint32_t s1 = look(kPorts + 0x10u), s2 = look(kPorts + 0x14u);
    group(6u, "USB device", [&] {
        if ((c0 & 1u) == 0u && (c2 & 1u) == 0u && (s2 & 1u) != 0u)
            show_all(0x11201000ULL, kDevice);
        else
            klog("left out\n");
    });
    group(7u, "xHCI", [&] {
        if ((c0 & 1u) != 0u || (c1 & 1u) != 0u || (s1 & 0xD01u) != 0xD01u) {
            klog("left out\n");
            return;
        }
        const uint32_t length = show(kXhci) & 0xFFu;
        (void)show(kXhci + 4u);
        (void)show(kXhci + 0x10u);
        if (length < 0x20u || length > 0x80u || (length & 3u) != 0u) return;
        (void)show(kXhci + length);
        (void)show(kXhci + length + 4u);
        (void)show(kXhci + length + 0x400u);
    });
}
/* Always on, as loader.c and the drivers read them after Linux too. */
void record_pins_and_power() noexcept {
    group(12u, "pins", [&] {
        for (uint32_t at = 0u; at < 7u; ++at) {
            (void)show(0x10005000ULL + at * 0x10u); /* direction, output, input */
            (void)show(0x10005100ULL + at * 0x10u);
            (void)show(0x10005200ULL + at * 0x10u);
        }
        for (uint32_t at = 0x300u; at <= 0x4B0u; at += 0x10u)
            (void)show(0x10005000ULL + at);
    });
    group(13u, "power domains", [&] {
        constexpr uint16_t kSpm[] = {0x16C, 0x170, 0x354, 0x504}, kInfra[] = {0x228, 0x724};
        show_all(0x10006000ULL, kSpm);
        show_all(0x10001000ULL, kInfra);
    });
    group(14u, "clock firmware", [&] {
        constexpr uint16_t kSram[] = {0x000, 0x004,  0x008,  0x00C,  0x010,  0x04C,  0x0A0, 0x0DC,
                                      0x130, 0x16C,  0x2A0,  0x354,  0x358,  0x35C,  0x37C, 0x380,
                                      0x384, 0x11E0, 0x11E4, 0x11E8, 0x1224, 0x1228, 0x122C};
        show_all(0x0011BC00ULL, kSram);
    });
}

void record_card() noexcept {
    group(15u, "card clocks and supplies", [&] {
        constexpr uint16_t kPll[] = {0x350, 0x354, 0x35C};
        show_all(0x1000C000ULL, kPll);
        (void)show(0x10000080ULL);
        mt6893_i2c::Session bus(mt6893_i2c::Bus::I2c5, 100u);
        /* LDO3, LDO5 and, for the touchscreen, LDO2: control, voltage */
        constexpr uint8_t kSupplies[] = {0x05, 0x09, 0x0B, 0x0F, 0x11, 0x15};
        for (const uint8_t reg : kSupplies) {
            uint8_t reply[mt6893_sd::kLdoReadBytes] = {};
            if (bus.read(mt6893_i2c::kCardSupplies, reg, reply, sizeof(reply)))
                klog("64.%x %x\n", reg, reply[0]);
            else
                klog("64.%x no answer\n", reg);
        }
    });
}

/* Settings and the state 0xE0, which keeps its bits when it is read; the events that Linux clears are at 0xD0. */
void record_charging() noexcept {
    constexpr uint8_t kCharger[] = {0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x1A, 0xE0}, kPort[] = {0x2F, 0x8F};
    group(17u, "charger", [&] {
        mt6893_i2c::Session bus(mt6893_i2c::Bus::I2c5, 100u);
        guarded([&] {
            for (const uint8_t reg : kCharger)
                byte(bus, 0x34u, reg);
        });
        group(18u, "USB-C port", [&] {
            for (const uint8_t reg : kPort)
                byte(bus, 0x4Eu, reg);
        });
    });
}

/* The gates and the multiplexer that ufs_stop.h asks for. */
void record_ufs() noexcept {
    group(16u, "UFS", [&] {
        if ((show(0x100000D0ULL) & (1u << 23)) != 0u ||
            (show(0x100010ACULL) & (1u << 28 | 1u << 13 | 1u << 11)) != 0u) {
            klog("left out\n");
            return;
        }
        constexpr uint16_t kHost[] = {0x00, 0x08, 0x20, 0x30, 0x34, 0x50, 0x54, 0x58, 0x60, 0x70, 0x78};
        show_all(0x11270000ULL, kHost);
    });
}

/* Last, so that a hang here loses nothing else. The pads need no clock. Linux reads the controller with these two clocks and never
 * touches the second gate, 0x11008E00: it stays out, as nothing shows which clock that block itself needs. */
void record_touch_bus() noexcept {
    group(19u, "touchscreen's pads", [&] {
        constexpr uint16_t kPads[] = {0x20, 0x60, 0x80, 0xD0};
        show_all(0x11F20000ULL, kPads);
    });
    group(20u, "I2C0", [&] {
        if ((show(0x10001090ULL) & (1u << 11)) != 0u || (show(0x100000B0ULL) & (1u << 15)) != 0u) {
            klog("left out\n");
            return;
        }
        constexpr uint32_t kTiming[] = {0x11015020u, 0x1101502Cu};
        for (const uint32_t pa : kTiming)
            klog("%x %x\n", pa, *reinterpret_cast<volatile uint16_t *>(static_cast<uint64_t>(pa)));
    });
}
} // namespace

extern "C" void record(void) {
    group(1u, "clocks", [&] {
        constexpr uint16_t kInfra[] = {0x0AC, 0x090, 0x094, 0x0D8}, kTop[] = {0x090, 0x0A0, 0x0B0, 0x110},
                           kPll[] = {0x308, 0x30C, 0x314};
        show_all(0x10001000ULL, kInfra);
        show_all(0x10000000ULL, kTop);
        show_all(0x1000C000ULL, kPll);
    });
    record_display();
    record_pins_and_power();
    record_power_chips();
    record_card();
    record_charging();
    record_ufs();
    guarded([] { record_usb(); });
    record_touch_bus();
    klog("end of the record\n");
}
