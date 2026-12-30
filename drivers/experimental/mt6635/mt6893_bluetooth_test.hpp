// SPDX-License-Identifier: MIT
#pragma once
/* First test of the MT6893's Bluetooth: switch the radio subsystem off, whoever left it on, start Bluetooth from nothing, ask
 * for its version, look whether it has this device's address and keeps it over a reset (macOS resets it before each use),
 * and switch it off again. It sends nothing on the air: inquiry and page scan stay off. The log never shows an address. */

#include "mt6893_bluetooth.hpp"

namespace malum::mt6893_bluetooth {

template <class Bus> class StartTest {
  public:
    explicit StartTest(Bus &bus) noexcept : bus_(bus), power_(bus), bluetooth_(bus, power_) {}

    bool run(const Files &files, unsigned rounds) noexcept {
        unsigned good = 0u;
        bluetooth_.log_copies(3u);
        bool ok = switch_off_linux(bus_, power_);
        for (unsigned i = 1u; ok && i <= rounds; ++i) {
            MT6893_RADIO_LOG(bus_, "Bluetooth start %u of %u\n", i, rounds);
            ok = bluetooth_.start(files, on_packet, this) && ask_version() && ask_address(files);
            ok = bluetooth_.stop() && ok;
            if (ok) ++good;
            bus_.ms(kOffMs);
        }
        MT6893_RADIO_LOG(bus_, "end: %s, %u of %u Bluetooth starts\n", good == rounds ? "PASSED" : "FAILED",
                         good, rounds);
        return good == rounds;
    }

  private:
    /* An HCI command without parameters. Its answer, from the status on, is then in answer_. */
    bool ask(uint8_t low, uint8_t high, uint32_t bytes) noexcept {
        const uint8_t command[4] = {1, low, high, 0};
        low_ = low, high_ = high, got_ = 0u;
        if (!bluetooth_.send({command, sizeof(command)})) return false;
        for (unsigned i = 0u; i < 1000u && got_ == 0u; ++i) {
            if (!bluetooth_.service()) return false;
            bus_.ms(1u);
        }
        if (got_ >= bytes && answer_[0] == 0u) return true;
        MT6893_RADIO_LOG(bus_, "Bluetooth: no good answer to %x%02x (%u bytes)\n", high, low, got_);
        return false;
    }
    bool ask_version() noexcept {
        if (!ask(0x01u, 0x10u, 9u)) return false;
        MT6893_RADIO_LOG(bus_, "Bluetooth version %u, manufacturer %u\n", answer_[1],
                         mt6893_wifi::le16(answer_ + 5));
        return true;
    }
    bool ask_address(const Files &files) noexcept {
        bool ours[2];
        for (unsigned i = 0u; i < 2u; ++i) {
            if ((i == 1u && !ask(0x03u, 0x0Cu, 1u)) || !ask(0x09u, 0x10u, 7u)) return false;
            ours[i] = mt6893_wifi::same(answer_ + 1, files.address, 6u);
        }
        MT6893_RADIO_LOG(bus_, "Bluetooth address: %s, after a reset: %s\n", ours[0] ? "ours" : "NOT ours",
                         ours[1] ? "ours" : "NOT ours");
        return true;
    }
    static void on_packet(void *self, Bytes p) noexcept {
        auto &t = *static_cast<StartTest *>(self);
        if (p.count < 7u || p.data[0] != 4u || p.data[1] != 0x0Eu || p.data[4] != t.low_ ||
            p.data[5] != t.high_)
            return;
        t.got_ = p.count - 6u < sizeof(t.answer_) ? p.count - 6u : static_cast<uint32_t>(sizeof(t.answer_));
        mt6893_wifi::copy(t.answer_, p.data + 6, t.got_);
    }

    Bus &bus_;
    Power<Bus> power_;
    Bluetooth<Bus> bluetooth_;
    uint8_t low_ = 0u, high_ = 0u, answer_[16] = {};
    uint32_t got_ = 0u;
};

} // namespace malum::mt6893_bluetooth
