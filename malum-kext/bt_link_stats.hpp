#pragma once
/* What passes between macOS and a Bluetooth controller, in numbers: enough to tell a chip that takes no more data from a
 * macOS that sends too late, and no address, name or payload. No kernel calls: tests/bt_port_driver.cpp covers it. */
#include <stdint.h>

namespace malum::bt {

struct LinkStats {
    uint32_t buffers, buffer_bytes; /* what the controller holds for classic links, from Read Buffer Size */
    uint32_t in_flight, most_in_flight;
    uint32_t links, ended;
    uint8_t last_reason; /* of the last link that ended */
    uint64_t sent_packets, sent_bytes, taken_packets, got_packets, got_bytes;
    /* Microseconds. The gap is between two packets of macOS, below a second: longer ones are pauses. */
    uint64_t longest_wait, longest_gap;

    /* A whole packet from macOS that the controller took. */
    void sent(const uint8_t *p, uint64_t now) noexcept {
        if (p[0] == 1u && p[1] == 0x03u && p[2] == 0x0cu) in_flight = links = 0u;
        if (p[0] != 2u) return;
        if (last_sent_ && now - last_sent_ < 1000000u && now - last_sent_ > longest_gap)
            longest_gap = now - last_sent_;
        last_sent_ = now;
        ++sent_packets;
        sent_bytes += size(p);
        if (in_flight++ == 0u) waiting_since_ = now;
        if (in_flight > most_in_flight) most_in_flight = in_flight;
    }

    /* A whole packet from the controller. */
    void got(const uint8_t *p, uint32_t bytes, uint64_t now) noexcept {
        if (p[0] == 2u) {
            ++got_packets;
            got_bytes += size(p);
            return;
        }
        if (p[0] != 4u || bytes < 3u || bytes != 3u + p[2]) return;
        const uint32_t length = p[2];
        const uint8_t *const v = p + 3;
        switch (p[1]) {
        case 0x03u: /* connection complete: classic, not voice */
            if (length == 11u && v[0] == 0u && v[9] == 1u) ++links;
            break;
        case 0x3eu: /* the same for Low Energy, old and new form */
            if (length >= 2u && (v[0] == 0x01u || v[0] == 0x0au) && v[1] == 0u) ++links;
            break;
        case 0x05u:
            if (length != 4u || v[0] != 0u) break;
            ++ended;
            last_reason = v[3];
            if (links) --links;
            if (!links) in_flight = 0u; /* the controller has thrown them away */
            break;
        case 0x0eu: /* Read Buffer Size */
            if (length == 11u && v[1] == 0x05u && v[2] == 0x10u && v[3] == 0u) {
                buffer_bytes = get16(v + 4);
                buffers = get16(v + 7);
            }
            break;
        case 0x13u:
            for (uint32_t i = 0; length && i < v[0] && 5u + i * 4u <= length; ++i) {
                const uint32_t n = get16(v + 3 + i * 4u);
                if (!n) continue;
                taken_packets += n;
                in_flight = n < in_flight ? in_flight - n : 0u;
                if (now - waiting_since_ > longest_wait) longest_wait = now - waiting_since_;
                waiting_since_ = now;
            }
            break;
        default:
            break;
        }
    }

    /* The extremes are those since the last report. */
    void reported() noexcept {
        longest_wait = longest_gap = 0u;
        most_in_flight = in_flight;
    }

  private:
    uint64_t last_sent_, waiting_since_;
    static uint32_t get16(const uint8_t *p) noexcept { return p[0] | static_cast<uint32_t>(p[1]) << 8; }
    static uint32_t size(const uint8_t *p) noexcept { return get16(p + 3); }
};

/* A controller that dies again right after each restart must not go on for ever: each start takes the radio that Wi-Fi
 * shares, and bluetoothd starts anew each time. */
struct RestartLimit {
    static constexpr uint32_t kInARow = 3u;
    static constexpr uint64_t kGoodUs = 60000000u;
    uint32_t in_a_row;
    uint64_t started;

    void up(uint64_t now) noexcept { started = now; }
    bool again(uint64_t now) noexcept {
        if (now - started >= kGoodUs) in_a_row = 0u;
        return ++in_a_row <= kInARow;
    }
};

} // namespace malum::bt
