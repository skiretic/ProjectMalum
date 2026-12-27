#pragma once
/* Second test of the MT6893's Wi-Fi: switch the subsystem off, whoever left it on, and start it from nothing: rails, radio
 * chip, firmware, calibration, a scan that only listens, off again. `rounds` times. */

#include "mt6893_wifi_settings.hpp"
#include "mt6893_wifi_start.hpp"
#include "mt6893_wifi_takeover.hpp"

namespace malum::mt6893_wifi {

/* Allowed everywhere: 2.4 GHz 1 to 11; 5 GHz only to listen. */
inline constexpr AllowedChannel kEverywhere[] = {
    {1, 1, false, false},  {1, 2, false, false},  {1, 3, false, false},  {1, 4, false, false},
    {1, 5, false, false},  {1, 6, false, false},  {1, 7, false, false},  {1, 8, false, false},
    {1, 9, false, false},  {1, 10, false, false}, {1, 11, false, false}, {1, 12, true, false},
    {1, 13, true, false},  {2, 36, true, false},  {2, 40, true, false},  {2, 44, true, false},
    {2, 48, true, false},  {2, 52, true, true},   {2, 56, true, true},   {2, 60, true, true},
    {2, 64, true, true},   {2, 100, true, true},  {2, 104, true, true},  {2, 108, true, true},
    {2, 112, true, true},  {2, 116, true, true},  {2, 120, true, true},  {2, 124, true, true},
    {2, 128, true, true},  {2, 132, true, true},  {2, 136, true, true},  {2, 140, true, true},
    {2, 144, true, true},  {2, 149, true, false}, {2, 153, true, false}, {2, 157, true, false},
    {2, 161, true, false}, {2, 165, true, false}};
inline constexpr unsigned kEverywhereCount = sizeof(kEverywhere) / sizeof(kEverywhere[0]);

template <class Bus> class ColdTest {
  public:
    ColdTest(Bus &bus, const mt6893_connsys::RailVoltages &volts) noexcept
        : bus_(bus), power_(bus, volts), mcu_(bus), start_(bus, power_, mcu_), survey_(bus, mcu_) {}

    bool run(const WifiFiles &files, unsigned rounds) noexcept {
        if (!silence()) return false;
        MT6893_RADIO_LOG(bus_, "switching off what Linux left\n");
        power_.force_off();
        unsigned good = 0u;
        for (unsigned i = 1u; i <= rounds; ++i) {
            MT6893_RADIO_LOG(bus_, "cold start %u of %u\n", i, rounds);
            survey_.begin();
            bool ok = start_.start(files, false) && survey_.ask_capability() &&
                      send_settings(bus_, mcu_, files.data, "00", kEverywhere, kEverywhereCount) &&
                      survey_.scan();
            ok = survey_.report() && ok;
            start_.stop();
            const mt6893_connsys::BusState s = mt6893_connsys::read_bus_state(bus_);
            MT6893_RADIO_LOG(bus_, "off: power %#x bus %#x %#x clock %#x\n", s.power, s.rx, s.tx, s.clock);
            if (!ok) break;
            ++good;
            bus_.ms(50u);
        }
        MT6893_RADIO_LOG(bus_, "end: %s, %u of %u cold starts\n", good == rounds ? "PASSED" : "FAILED", good,
                         rounds);
        return good == rounds;
    }

  private:
    /* Linux's DMA must be quiet before its power goes: a transfer cut in the middle can block the bus. */
    bool silence() noexcept {
        mt6893_connsys::Subsystem<Bus> chip(bus_);
        if (!chip.look()) return true;
        if (!chip.firmware_ready()) return true;
        if (!chip.wake() || !chip.own()) {
            MT6893_RADIO_LOG(bus_, "no answer: switching it off as it is\n");
            return true;
        }
        if (chip.stop_dma()) return true;
        MT6893_RADIO_LOG(bus_, "end: FAILED, the DMA does not stop\n");
        return false;
    }

    Bus &bus_;
    mt6893_connsys::Power<Bus> power_;
    Mcu<Bus> mcu_;
    WifiStart<Bus> start_;
    Survey<Bus> survey_;
};

} // namespace malum::mt6893_wifi
