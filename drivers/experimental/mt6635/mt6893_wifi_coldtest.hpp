// SPDX-License-Identifier: MIT
#pragma once
/* Second test of the MT6893's Wi-Fi: switch the subsystem off, whoever left it on, and start it from nothing: rails, radio
 * chip, firmware, calibration, a scan that only listens, off again. `rounds` times. */

#include "mt6893_wifi_settings.hpp"
#include "mt6893_wifi_start.hpp"
#include "mt6893_wifi_takeover.hpp"

namespace malum::mt6893_wifi {

template <class Bus> class ColdTest {
  public:
    explicit ColdTest(Bus &bus) noexcept
        : bus_(bus), power_(bus), mcu_(bus), start_(bus, power_, mcu_), survey_(bus, mcu_) {}

    bool run(const WifiFiles &files, unsigned rounds) noexcept {
        if (!mt6893_connsys::switch_off_linux(bus_, power_)) return ended(0u, rounds);
        unsigned good = 0u;
        for (unsigned i = 1u; i <= rounds; ++i) {
            MT6893_RADIO_LOG(bus_, "cold start %u of %u\n", i, rounds);
            survey_.begin();
            bool ok = start_.start(files, false, Calibration::Observed) && survey_.ask_capability() &&
                      take_address(files) && send_settings(bus_, mcu_, files.data, kWorld) && survey_.scan();
            ok = survey_.report() && ok && start_.calibrated();
            const bool off = start_.stop();
            const mt6893_connsys::BusState s = mt6893_connsys::read_bus_state(bus_);
            MT6893_RADIO_LOG(bus_, "off: power %#x bus %#x %#x clock %#x\n", s.power, s.rx, s.tx, s.clock);
            if (!off) MT6893_RADIO_LOG(bus_, "it did not go off: no further round\n");
            if (!ok || !off) break;
            ++good;
            bus_.ms(kRestMs);
        }
        return ended(good, rounds);
    }

  private:
    static constexpr uint32_t kRestMs = mt6893_connsys::kOffMs;

    bool take_address(const WifiFiles &files) noexcept {
        uint8_t address[6];
        const bool known = choose_address(files.data, survey_.able(), address);
        if (known) survey_.use_address(address);
        MT6893_RADIO_LOG(bus_, "station address: %s\n",
                         !known                       ? "NONE"
                         : survey_.able().has_address ? "the device's data and the firmware have one"
                                                      : "from the device's data");
        return known;
    }

    bool ended(unsigned good, unsigned rounds) noexcept {
        MT6893_RADIO_LOG(bus_, "end: %s, %u of %u cold starts\n", good == rounds ? "PASSED" : "FAILED", good,
                         rounds);
        return good == rounds;
    }

    Bus &bus_;
    mt6893_connsys::Power<Bus> power_;
    Mcu<Bus> mcu_;
    WifiStart<Bus> start_;
    Survey<Bus> survey_;
};

} // namespace malum::mt6893_wifi
