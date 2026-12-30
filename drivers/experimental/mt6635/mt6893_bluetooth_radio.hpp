// SPDX-License-Identifier: MIT
#pragma once
/* The MT6893's Bluetooth behind HciRadio, for macOS's serial port (bt_hci_port.cpp).
 *
 * Shared is what Wi-Fi uses too:
 *   Power<Bus> &power();     only between lock() and unlock()
 *   bool prepare();          with the lock: what Linux left is switched off, once. False: the chip must not be used
 *   void lock(), unlock();
 *   void wait_for_turn();    without the lock: Wi-Fi has been started, or has failed, or takes too long */

#include "bt_radio.hpp"
#include "mt6893_bluetooth.hpp"

namespace malum::mt6893_bluetooth {

template <class Bus, class Shared> class HciDevice final : public bt::HciRadio {
  public:
    HciDevice(Bus &bus, Shared &shared, const Files &files) noexcept
        : bus_(bus), shared_(shared), files_(files), bluetooth_(bus, shared.power()) {}

    bool start(const bt::RadioEvents &events) noexcept override {
        events_ = events;
        shared_.wait_for_turn();
        shared_.lock();
        __atomic_store_n(&starting_, true, __ATOMIC_SEQ_CST);
        const bool ok = !__atomic_load_n(&ending_, __ATOMIC_SEQ_CST) && shared_.prepare() &&
                        bluetooth_.start(files_, deliver, this);
        __atomic_store_n(&starting_, false, __ATOMIC_SEQ_CST);
        shared_.unlock();
        MT6893_RADIO_LOG(bus_, "Bluetooth %s\n", ok ? "started" : "NOT started");
        return ok;
    }
    void stop() noexcept override {
        shared_.lock();
        const bool off = bluetooth_.stop();
        shared_.unlock();
        if (!off) MT6893_RADIO_LOG(bus_, "some of Bluetooth STAYS ON\n");
    }
    bool send(const uint8_t *data, uint32_t bytes) noexcept override {
        return bluetooth_.send({data, bytes});
    }
    bool service() noexcept override { return bluetooth_.service(); }

    /* There is no start afterwards. One that is under way may start the DMA again: then the answer is false. */
    bool quiesce() noexcept override {
        __atomic_store_n(&ending_, true, __ATOMIC_SEQ_CST);
        const bool starting = __atomic_load_n(&starting_, __ATOMIC_SEQ_CST);
        return bluetooth_.quiet() && !starting;
    }

  private:
    static_assert(Bluetooth<Bus>::kServiceBytes <= bt::kMaxServiceBytes);
    static_assert(PacketReader::kMax == bt::kMaxPacketBytes);
    static void deliver(void *self, Bytes packet) noexcept {
        const bt::RadioEvents &e = static_cast<HciDevice *>(self)->events_;
        e.packet(e.context, packet.data, packet.count);
    }

    Bus &bus_;
    Shared &shared_;
    const Files &files_;
    Bluetooth<Bus> bluetooth_;
    bt::RadioEvents events_{};
    bool starting_ = false, ending_ = false;
};

} // namespace malum::mt6893_bluetooth
