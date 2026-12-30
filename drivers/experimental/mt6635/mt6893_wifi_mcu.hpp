// SPDX-License-Identifier: MIT
#pragma once
/* Commands to the MT6893's Wi-Fi firmware and what comes back: answers, events, frames. One thread at a time.
 *
 * Sources of the firmware's layouts: mt6893_wifi_frames.hpp, mt6893_wifi_station.hpp. */

#include "mt6893_wifi_frames.hpp"
#include "mt6893_wifi_rings.hpp"

namespace malum::mt6893_wifi {

/* Who gets what the firmware sends while a command waits for its answer. The views end with the call. */
struct Listener {
    void *context;
    void (*event)(void *, const Event &);
    void (*frame)(void *, const Frame &);
    void (*sent)(void *, Bytes report) = nullptr; /* frames whose buffers come back: decode_sent() */
};

struct ReceiveCounts {
    uint32_t events, frames, sent, bad, other;
};

template <class Bus> class Mcu {
  public:
    static constexpr uint32_t kAnswerMs = 2000u;

    explicit Mcu(Bus &bus) noexcept : bus_(bus), rings_(bus) {}
    Rings<Bus> &rings() noexcept { return rings_; }
    const ReceiveCounts &counts() const noexcept { return counts_; }
    void listen(const Listener &listener) noexcept { listener_ = listener; }

    /* Queues a command. `sequence`: what the answer will carry. */
    bool send(Command id, bool set, Bytes payload, uint8_t *sequence = nullptr) noexcept {
        if (payload.count > kCommandBytesMax - kCommandHeader) return false;
        (void)rings_.reap(TxRing::Commands);
        const uint8_t number = next_sequence();
        if (sequence) *sequence = number;
        return rings_.send_command(out_, encode_command(out_, id, set, number, payload));
    }

    /* Sends a command and waits for its answer, which must be the event `answer`. Returns its length, or -1. */
    int32_t ask(Command id, bool set, Bytes payload, EventId answer, uint8_t *to, uint32_t space) noexcept {
        uint8_t sequence = 0u;
        if (!send(id, set, payload, &sequence)) return not_sent(static_cast<unsigned>(id));
        return wait(static_cast<unsigned>(id),
                    {true, false, false, static_cast<uint8_t>(answer), sequence, to, space, 0u}, kAnswerMs);
    }
    /* The same before the main firmware runs. */
    int32_t ask_loader(LoaderCommand id, Bytes payload, LoaderEvent answer, uint8_t *to, uint32_t space,
                       uint32_t limit_ms) noexcept {
        if (payload.count > kCommandBytesMax - kCommandHeader) return -1;
        (void)rings_.reap(TxRing::Commands);
        const uint8_t sequence = next_sequence();
        if (!rings_.send_command(out_, encode_loader_command(out_, id, sequence, payload)))
            return not_sent(static_cast<unsigned>(id));
        return wait(static_cast<unsigned>(id),
                    {true, false, true, static_cast<uint8_t>(answer), sequence, to, space, 0u}, limit_ms);
    }

    /* Takes up to `limit` buffers from each ring: events first, then what was sent, then data. Returns how many. */
    unsigned service(unsigned limit) noexcept {
        static constexpr RxRing kOrder[] = {RxRing::Events, RxRing::Sent0, RxRing::Sent1, RxRing::Data0,
                                            RxRing::Data1};
        unsigned total = 0u;
        for (const RxRing ring : kOrder)
            for (unsigned i = 0u; i < limit; ++i) {
                const uint32_t bytes = rings_.receive(ring, in_, sizeof(in_));
                if (bytes == 0u) break;
                ++total;
                handle({in_, bytes});
            }
        return total;
    }

  private:
    struct Wanted {
        bool waiting, got, loader;
        uint8_t id, sequence;
        uint8_t *to;
        uint32_t space, count;
    };

    uint8_t next_sequence() noexcept { /* never 0 */
        return sequence_ = sequence_ == 255u ? 1u : static_cast<uint8_t>(sequence_ + 1u);
    }
    int32_t not_sent(unsigned id) noexcept {
        MT6893_RADIO_LOG(bus_, "command %#x not sent\n", id);
        return -1;
    }
    int32_t wait(unsigned id, const Wanted &wanted, uint32_t limit_ms) noexcept {
        wanted_ = wanted;
        const uint64_t start = bus_.now_us();
        while (!wanted_.got && bus_.now_us() - start < limit_ms * 1000ull)
            if (service(32u) == 0u) bus_.ms(1u);
        wanted_.waiting = false;
        if (wanted_.got) return static_cast<int32_t>(wanted_.count);
        (void)rings_.reap(TxRing::Commands);
        MT6893_RADIO_LOG(bus_, "command %#x: no answer in %u ms; the chip %s it\n", id, limit_ms,
                         rings_.tx_pending(TxRing::Commands) == 0u ? "fetched" : "did not fetch");
        return -1;
    }

    void handle(Bytes buffer) noexcept {
        Event event{};
        Frame frame{};
        switch (decode(buffer, event, frame)) {
        case Received::Event:
            ++counts_.events;
            if (const Bytes answer = wanted_.loader ? event.loader_payload : event.payload;
                wanted_.waiting && !wanted_.got && event.id == wanted_.id &&
                event.sequence == wanted_.sequence && answer.count <= wanted_.space) {
                copy(wanted_.to, answer.data, answer.count);
                wanted_.count = answer.count;
                wanted_.got = true;
            } else if (listener_.event) {
                listener_.event(listener_.context, event);
            }
            break;
        case Received::Frame:
            ++counts_.frames;
            if (listener_.frame) listener_.frame(listener_.context, frame);
            break;
        case Received::Sent:
            ++counts_.sent;
            if (listener_.sent) listener_.sent(listener_.context, buffer);
            break;
        case Received::Bad:
            ++counts_.bad;
            break;
        case Received::Nothing:
            ++counts_.other;
            break;
        }
    }

    Bus &bus_;
    Rings<Bus> rings_;
    Listener listener_{};
    ReceiveCounts counts_{};
    Wanted wanted_{};
    uint8_t sequence_ = 0u;
    alignas(8) uint8_t out_[kCommandBytesMax];
    alignas(8) uint8_t in_[kReceiveBytes];
};

} // namespace malum::mt6893_wifi
