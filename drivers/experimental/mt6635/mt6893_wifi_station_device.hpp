// SPDX-License-Identifier: MIT
#pragma once
/* The MT6893's Wi-Fi from no power to a RadioLink that can scan and join, and back. Used by the kext's RadioDevice and by
 * the tests. */

#include "mt6893_wifi_link.hpp"
#include "mt6893_wifi_start.hpp"

namespace malum::mt6893_wifi {

template <class Bus> class StationDevice {
  public:
    using Power = mt6893_connsys::Power<Bus>;

    /* `power` is shared with Bluetooth: its owner holds a lock around start() and stop(). */
    StationDevice(Bus &bus, Power &power) noexcept
        : bus_(bus), power_(power), mcu_(bus), start_(bus, power, mcu_), link_(bus, mcu_) {}

    Link<Bus> &link() noexcept { return link_; }

    bool start(const WifiFiles &files, const wifi_native::RadioEvents &events,
               uint8_t (&address)[6]) noexcept {
        stop();
        (void)choose_address(files.data, Capability{}, address); /* known without the radio */
        mcu_.listen({});
        __atomic_store_n(&starting_, true, __ATOMIC_SEQ_CST);
        bool ok = !__atomic_load_n(&ending_, __ATOMIC_SEQ_CST) && start_.start(files, false);
        if (ok && !settle(files, events, address)) {
            stop();
            ok = false;
        }
        __atomic_store_n(&starting_, false, __ATOMIC_SEQ_CST);
        return ok;
    }

    void refuse(uint32_t starts) noexcept { start_.refuse(starts); }

    /* False: some of it stays on. */
    bool stop() noexcept {
        link_.halt();
        return start_.stop();
    }

    /* For the end of macOS: nothing may write to memory by itself any more. No lock, no wait for other threads.
     * There is no start afterwards. One that is under way may switch the DMA on again: then the answer is false. */
    bool quiesce() noexcept {
        __atomic_store_n(&ending_, true, __ATOMIC_SEQ_CST);
        const bool starting = __atomic_load_n(&starting_, __ATOMIC_SEQ_CST);
        if (!start_.uses_dma()) return !starting;
        if (!mt6893_connsys::read_bus_state(bus_).on()) return false;
        bool idle = true;
        for (const uint32_t dma : mt6893_connsys::kDmaEngines)
            change(bus_, dma + mt6893_connsys::kDmaControl, mt6893_connsys::kTxOn | mt6893_connsys::kRxOn,
                   0u);
        for (const uint32_t dma : mt6893_connsys::kDmaEngines)
            idle = mt6893_connsys::Subsystem<Bus>(bus_).wait_idle(dma) && idle;
        return idle && !starting;
    }

  private:
    bool settle(const WifiFiles &files, const wifi_native::RadioEvents &events,
                uint8_t (&address)[6]) noexcept {
        uint8_t answer[1024];
        Capability able{};
        const int32_t bytes =
            mcu_.ask(Command::Capability, false, {nullptr, 0u}, EventId::Capability, answer, sizeof(answer));
        if (bytes < 0) return false;
        if (!decode_capability({answer, static_cast<uint32_t>(bytes)}, able) || !able.has_radio) {
            MT6893_RADIO_LOG(bus_, "the firmware's answer has no radio in it\n");
            return false;
        }
        if (!choose_address(files.data, able, address)) {
            MT6893_RADIO_LOG(bus_, "neither the device's data nor the firmware has an address\n");
            return false;
        }
        return send_settings(bus_, mcu_, files.data, kWorld) && link_.start(events, address);
    }

    Bus &bus_;
    Power &power_;
    Mcu<Bus> mcu_;
    WifiStart<Bus> start_;
    Link<Bus> link_;
    bool starting_ = false, ending_ = false;
};

} // namespace malum::mt6893_wifi
