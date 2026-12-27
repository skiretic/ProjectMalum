#pragma once
/* First test of the MT6893's Bluetooth: switch the radio subsystem off, whoever left it on, start Bluetooth from nothing, ask
 * for its version, and switch it off again. It sends nothing on the air: inquiry and page scan stay off. */

#include "mt6893_bluetooth.hpp"

namespace malum::mt6893_bluetooth {

template <class Bus> class StartTest {
  public:
    explicit StartTest(Bus &bus) noexcept : bus_(bus), power_(bus), bluetooth_(bus, power_) {}

    bool run(const Files &files, unsigned rounds) noexcept {
        unsigned good = 0u;
        bool ok = switch_off_linux(bus_, power_);
        for (unsigned i = 1u; ok && i <= rounds; ++i) {
            MT6893_RADIO_LOG(bus_, "Bluetooth start %u of %u\n", i, rounds);
            ok = bluetooth_.start(files, on_packet, this) && ask_version();
            ok = bluetooth_.stop() && ok;
            if (ok) ++good;
            bus_.ms(kOffMs);
        }
        MT6893_RADIO_LOG(bus_, "end: %s, %u of %u Bluetooth starts\n", good == rounds ? "PASSED" : "FAILED",
                         good, rounds);
        return good == rounds;
    }

  private:
    bool ask_version() noexcept {
        const uint8_t command[4] = {1, 0x01, 0x10, 0}; /* read local version */
        got_ = false;
        if (!bluetooth_.send({command, sizeof(command)})) return false;
        for (unsigned i = 0u; i < 1000u && !got_; ++i) {
            if (!bluetooth_.service()) return false;
            bus_.ms(1u);
        }
        if (!got_) MT6893_RADIO_LOG(bus_, "Bluetooth: no version\n");
        return got_;
    }
    static void on_packet(void *self, Bytes p) noexcept {
        auto &t = *static_cast<StartTest *>(self);
        if (p.count < 15u || p.data[0] != 4u || p.data[1] != 0x0Eu || p.data[4] != 1u || p.data[5] != 0x10u ||
            p.data[6] != 0u)
            return;
        t.got_ = true;
        MT6893_RADIO_LOG(t.bus_, "Bluetooth version %u, manufacturer %u\n", p.data[7],
                         mt6893_wifi::le16(p.data + 11));
    }

    Bus &bus_;
    Power<Bus> power_;
    Bluetooth<Bus> bluetooth_;
    bool got_ = false;
};

} // namespace malum::mt6893_bluetooth
