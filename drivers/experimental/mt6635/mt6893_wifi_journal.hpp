// SPDX-License-Identifier: MIT
#pragma once
/* What a join says about itself in the log: each step once, so that the last line shows where it ended. No names, keys or
 * whole addresses. The number of lines per join is bounded, because an access point can repeat its frames for ever. */

#include "mt6893_wifi_transmit.hpp"

namespace malum::mt6893_wifi {

template <class Bus> class Journal {
  public:
    enum Once : uint8_t { DataOut = 1u, DataIn = 2u, GroupIn = 4u };
    static constexpr unsigned kLines = 32u;

    explicit Journal(Bus &bus) noexcept : bus_(bus) {}

    void begin() noexcept {
        lines_ = kLines;
        done_ = 0u;
        forget();
    }
    /* The radio starts again or the link is gone: reports that still come belong to nobody. */
    void forget() noexcept {
        for (Waiting &w : waiting_)
            w = {};
    }

    template <class... Args> void line(const char *format, Args... args) noexcept {
        if (lines_ == 0u) return;
        --lines_;
        bus_.log(format, args...);
    }
    bool first(Once what) noexcept {
        if ((done_ & what) != 0u) return false;
        done_ = static_cast<uint8_t>(done_ | what);
        return true;
    }
    bool seen(Once what) const noexcept { return (done_ & what) != 0u; }

    /* A frame is in the ring, and the firmware will report on it. */
    void sent(const char *what, uint8_t report) noexcept {
        line("[MT6893-CONNSYS] join: %s given to the chip\n", what);
        waiting_[next_] = {what, bus_.now_us(), report};
        next_ = (next_ + 1u) % kWaiting;
    }
    /* "Send done": number, status (0: acknowledged), ..., transmissions, ..., flags at 8 (bit 0: the transmissions are
     * valid, bit 1: the hardware's own status follows at 28; its bits 16 to 18: no acknowledgement, no answer to RTS,
     * waited too long). */
    void reported(Bytes p) noexcept {
        if (p.count < 9u || p.data[0] == 0u) return;
        for (Waiting &w : waiting_) {
            if (!w.what || w.report != p.data[0]) continue;
            const unsigned ms = static_cast<unsigned>((bus_.now_us() - w.since_us) / 1000u);
            const unsigned tries = (p.data[8] & 1u) != 0u ? p.data[5] : 0u;
            const bool status = (p.data[8] & 2u) != 0u && p.count >= 32u;
            line("[MT6893-CONNSYS] join: %s: send status %u, %u tries, after %u ms, hardware %s %#x\n",
                 w.what, static_cast<unsigned>(p.data[1]), tries, ms, status ? "says" : "silent",
                 status ? static_cast<unsigned>(le32(p.data + 28)) : 0u);
            w = {};
            return;
        }
    }
    /* No report is not the same as no acknowledgement: nothing is known about that frame. */
    void tick(uint64_t now_us) noexcept {
        for (Waiting &w : waiting_) {
            if (!w.what || now_us - w.since_us < kReportUs) continue;
            line("[MT6893-CONNSYS] join: %s: no report about sending\n", w.what);
            w = {};
        }
    }

  private:
    struct Waiting {
        const char *what;
        uint64_t since_us;
        uint8_t report;
    };
    static constexpr unsigned kWaiting = 8u;
    static constexpr uint64_t kReportUs = 1000000u;
    Bus &bus_;
    Waiting waiting_[kWaiting] = {};
    unsigned next_ = 0u, lines_ = 0u;
    uint8_t done_ = 0u;
};

/* Which message of a handshake an EAPOL frame is, as far as its open part tells: the "key information" field. */
inline unsigned key_information(Bytes ethernet) noexcept {
    return ethernet.count >= 21u ? static_cast<unsigned>(ethernet.data[19] << 8 | ethernet.data[20]) : 0u;
}

} // namespace malum::mt6893_wifi
