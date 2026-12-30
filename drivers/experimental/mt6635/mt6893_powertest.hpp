// SPDX-License-Identifier: MIT
#pragma once
/* First test of the power of the MT6893's radio subsystem (mt6893_radio_power.hpp): switch it off, whoever left it on, then bring up
 * only what Wi-Fi and Bluetooth have in common, read its numbers and settings back, and switch it off again. No firmware is
 * loaded, neither processor starts, and nothing is sent. Round by round for Wi-Fi alone, Bluetooth alone, and for both, of which
 * one goes first. The supplies' registers are logged before, while it is on, and afterwards.
 *
 * What belongs to one device is not read: the fuses, their copies, and the trim that is made from them. */

#include "mt6893_connsys_shared.hpp"
#include "mt6893_radio_files.hpp"

namespace malum::mt6893_connsys {

/* Settings that the start has to leave behind. Two ranges of registers are read whole. */
inline constexpr uint32_t kPowerTestReads[] = {
    0x10001228u, 0x10001724u, 0x10005050u, 0x10005150u, 0x10005450u, 0x10005460u, 0x10006304u, 0x1000616Cu,
    0x10006170u, 0x10007018u, 0x1020E504u, 0x11EA0000u, 0x18060124u, 0x18060184u, 0x180601A4u, 0x180601A8u,
    0x180601C4u, 0x180601D4u, 0x180601D8u, 0x180601DCu, 0x18000008u, 0x18000038u, 0x1800003Cu, 0x18000050u,
    0x18000054u, 0x18000090u, 0x18001000u, 0x180010F0u, 0x18001834u, 0x18001838u, 0x1800183Cu, 0x18001840u,
    0x18001844u, 0x18001848u, 0x1800184Cu, 0x18001850u, 0x18001854u, 0x18001860u, 0x18001900u, 0x18001A00u,
    0x18001B00u, 0x18001C00u, 0x18002004u, 0x18002018u, 0x18003000u, 0x18003004u, 0x18003008u, 0x18003010u,
    0x18003018u, 0x18003040u, 0x18003058u, 0x18003078u, 0x18003094u, 0x180030F4u, 0x18003100u, 0x1800400Cu,
    0x1800F000u, 0x18052800u, 0x18052830u, 0x18052834u, 0x18052838u};
inline constexpr uint32_t kPowerTestCommands = 0x18005004u, kPowerTestCommandCount = 38u;
/* Of the radio chip. */
inline constexpr uint32_t kPowerTestChip[] = {0x02Cu, 0x064u, 0x070u, 0x0BCu, 0x380u,
                                              0x384u, 0x390u, 0x394u, 0xA18u, 0xA1Cu};

template <class Bus> class PowerTest {
  public:
    explicit PowerTest(Bus &bus) noexcept : bus_(bus), power_(bus) {}

    bool run(unsigned rounds) noexcept {
        supplies("before");
        unsigned good = 0u;
        bool ok = switch_off_linux(bus_, power_);
        for (unsigned i = 1u; ok && i <= rounds; ++i) {
            const unsigned kind = i % 3u; /* 1: Wi-Fi, 2: Bluetooth, 0: both */
            const Radio first = kind == 2u || (kind == 0u && i % 2u != 0u) ? Radio::Bluetooth : Radio::Wifi;
            const Radio second = first == Radio::Wifi ? Radio::Bluetooth : Radio::Wifi;
            MT6893_RADIO_LOG(bus_, "power %u of %u: %s\n", i, rounds, name(first));
            ok = power_.switch_on(first) && look(first, i <= 6u);
            if (ok && kind == 0u) {
                MT6893_RADIO_LOG(bus_, "power %u of %u: %s joins\n", i, rounds, name(second));
                ok = power_.switch_on(second) && look(second, i <= 6u);
                ok = power_.switch_off(first) && ok && look(second, i <= 6u);
                ok = power_.switch_off(second) && ok;
            } else {
                ok = power_.switch_off(first) && ok;
            }
            const BusState s = read_bus_state(bus_);
            MT6893_RADIO_LOG(bus_, "off: power %#x bus %#x %#x clock %#x\n", s.power, s.rx, s.tx, s.clock);
            supplies("off");
            ok = ok && !s.on();
            if (ok) ++good;
        }
        /* Whatever happened: nothing is left on. */
        if (!ok && !power_.force_off()) MT6893_RADIO_LOG(bus_, "some of it STAYS ON\n");
        MT6893_RADIO_LOG(bus_, "end: %s, %u of %u power rounds\n", ok && good == rounds ? "PASSED" : "FAILED",
                         good, rounds);
        return ok && good == rounds;
    }

  private:
    static const char *name(Radio r) noexcept { return r == Radio::Wifi ? "Wi-Fi" : "Bluetooth"; }

    /* Control, state and voltage of the 1.8 V, the 1.3 V and the two 3.3 V supplies, and the converter in front. Reads only. */
    void supplies(const char *when) noexcept {
        constexpr uint16_t at[12] = {0x1C2Eu, 0x1C32u, 0x1C1Cu, 0x1C20u, 0x202Eu, 0x1BE2u,
                                     0x1BE6u, 0x1F98u, 0x1C08u, 0x1C0Cu, 0x1F9Cu, 0x18B4u};
        unsigned v[12];
        for (unsigned i = 0u; i < 12u; ++i) {
            uint16_t now = 0u;
            v[i] = bus_.pmic_read(at[i], now) ? now : 0xFFFFFu;
        }
        MT6893_RADIO_LOG(bus_,
                         "supplies %s: 1.8 V %x %x, 1.3 V %x %x voltage %x, 3.3 V %x %x voltage %x, "
                         "3.3 V Wi-Fi %x %x voltage %x, VS2 %x\n",
                         when, v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[8], v[9], v[10], v[11]);
        /* A high output with use 0 would feed a radio chip without supply. */
        MT6893_RADIO_LOG(bus_, "pin 180 %s: use %u, output %u, level %u\n", when,
                         bus_.rd(0x10005460u) >> 16 & 7u, bus_.rd(0x10005050u) >> 20 & 1u,
                         bus_.rd(0x10005150u) >> 20 & 1u);
    }

    bool look(Radio radio, bool settings) noexcept {
        const Awake<Bus> awake(power_, radio);
        if (!awake) {
            MT6893_RADIO_LOG(bus_, "does not wake up\n");
            return false;
        }
        uint32_t chip = 0u;
        const bool answers = power_.chip_read(0x02Cu, chip);
        MT6893_RADIO_LOG(bus_, "numbers: subsystem %#x, radio chip %#x\n", bus_.rd(kInfraId), chip);
        supplies("on");
        if (settings) show();
        if (!answers || !power_.bus_clocks(true)) return false;
        const uint32_t on = bus_.rd(0x18003008u);
        const bool given = power_.bus_clocks(false);
        const uint32_t off = bus_.rd(0x18003008u);
        MT6893_RADIO_LOG(bus_, "start clocks: %#x, then %#x\n", on, off);
        return given && (on >> 20 & 3u) == 3u && (off >> 20 & 3u) == 0u && bus_.rd(kInfraId) == kInfraIdValue;
    }

    /* One line for each four registers. The memory that keeps the log flips bits: hence the checksum. */
    void show() noexcept {
        count_ = 0u;
        for (const uint32_t at : kPowerTestReads)
            add(at, bus_.rd(at));
        for (uint32_t i = 0u; i < kPowerTestCommandCount; ++i)
            add(kPowerTestCommands + i * 4u, bus_.rd(kPowerTestCommands + i * 4u));
        for (const uint32_t at : kPowerTestChip) {
            uint32_t v = 0u;
            add(at, power_.chip_read(at, v) ? v : kDeadRead);
        }
        flush();
    }
    void add(uint32_t at, uint32_t value) noexcept {
        at_[count_] = at;
        value_[count_++] = value;
        if (count_ == 4u) flush();
    }
    void flush() noexcept {
        if (count_ == 0u) return;
        for (unsigned i = count_; i < 4u; ++i)
            at_[i] = value_[i] = 0u;
        uint8_t all[32];
        for (unsigned i = 0u; i < 4u; ++i) {
            mt6893_wifi::put32(all + i * 8u, at_[i]);
            mt6893_wifi::put32(all + i * 8u + 4u, value_[i]);
        }
        MT6893_RADIO_LOG(bus_, "reads %08x=%08x %08x=%08x %08x=%08x %08x=%08x checksum %08x\n", at_[0],
                         value_[0], at_[1], value_[1], at_[2], value_[2], at_[3], value_[3],
                         mt6893_radio::crc32({all, sizeof(all)}));
        count_ = 0u;
    }

    Bus &bus_;
    Power<Bus> power_;
    uint32_t at_[4] = {}, value_[4] = {};
    unsigned count_ = 0u;
};

} // namespace malum::mt6893_connsys
