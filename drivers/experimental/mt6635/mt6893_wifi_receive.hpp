// SPDX-License-Identifier: MIT
#pragma once
/* From received data frames to what macOS gets: Ethernet frames, in order, each once, and only authentic ones.
 *
 * The chip checks and decrypts, and may already have replaced the 802.11 header and taken aggregates apart. All the rest
 * is done here: 802.11 to Ethernet, aggregates, fragments, duplicates, the order within a block acknowledgement
 * agreement, and the packet numbers that expose replays. No hardware access and nothing of the MT6893 beyond Frame.
 *
 * Everything in a frame is untrusted. The rules against mixing plain and encrypted parts follow the FragAttacks paper
 * (Vanhoef 2021) and IEEE 802.11-2020, 10.23.2 and 12.5.3.4.4. */

#include "mt6893_wifi_frames.hpp"

namespace malum::mt6893_wifi {

inline constexpr unsigned kTids = 9u; /* 8: frames without a traffic class */
inline constexpr unsigned kWindowMax = 64u;
inline constexpr uint32_t kEthernetMax = 1514u, kFragmentsMax = 2400u;
inline constexpr uint64_t kGapUs = 100000u;

inline constexpr bool earlier(uint32_t a, uint32_t b) noexcept { /* sequence numbers, 12 bits */
    return a != b && ((b - a) & 0xFFFu) < 0x800u;
}

struct ReceiveDrops {
    uint32_t bad, foreign, plain, replayed, twice, late, no_room;
};

class Receiver {
  public:
    using Deliver = void (*)(void *context, Bytes ethernet);

    void begin(const uint8_t own[6], const uint8_t bssid[6], bool open, Deliver deliver,
               void *context) noexcept {
        copy(own_, own, 6u);
        copy(bssid_, bssid, 6u);
        open_ = open;
        keyed_ = group_seen_ = false;
        for (unsigned i = 0u; i < 4u; ++i)
            group_key(i, false, 0u);
        for (uint64_t &n : numbers_)
            n = 0u;
        drops_ = {};
        fragment_ = {};
        deliver_ = deliver;
        context_ = context;
        for (unsigned i = 0u; i < kStored; ++i)
            stored_[i].next = i + 1u < kStored ? static_cast<int16_t>(i + 1u) : kNone;
        free_ = 0;
        for (Window &w : windows_) {
            w.active = w.seen = w.parts_open = false;
            w.count = 0u;
            for (Slot &s : w.slots)
                s = {};
        }
    }
    void end() noexcept { deliver_ = nullptr; }
    const ReceiveDrops &drops() const noexcept { return drops_; }

    /* A new pairwise key: its numbers start again, and nothing that was received under the old one may complete a frame
     * of the new one. */
    void pairwise_key(bool present) noexcept {
        for (Window &w : windows_)
            flush(w);
        keyed_ = present;
        for (uint64_t &n : numbers_)
            n = 0u;
        fragment_ = {};
    }
    void group_key(unsigned index, bool present, uint64_t last) noexcept {
        if (index >= 4u) return;
        group_present_[index] = present;
        group_numbers_[index] = last;
    }

    /* The firmware has agreed on block acknowledgement. */
    void agree(unsigned tid, uint32_t start, unsigned size) noexcept {
        if (tid >= 8u || size == 0u) return;
        Window &w = windows_[tid];
        flush(w);
        w.active = true;
        w.head = start & 0xFFFu;
        w.size = static_cast<uint8_t>(size < kWindowMax ? size : kWindowMax);
    }
    void disagree(unsigned tid) noexcept {
        if (tid >= 8u) return;
        flush(windows_[tid]);
        windows_[tid].active = false;
    }
    /* A block acknowledgement request: the sender has given up everything before `start`. */
    void move(unsigned tid, uint32_t start) noexcept {
        if (tid >= 8u || !windows_[tid].active || !earlier(windows_[tid].head, start & 0xFFFu)) return;
        advance(windows_[tid], start & 0xFFFu);
        release_ready(windows_[tid]);
    }

    /* Gaps that nobody will fill any more. */
    void tick(uint64_t now_us) noexcept {
        for (Window &w : windows_) {
            if (w.count == 0u || now_us - w.gap_us < kGapUs) continue;
            uint32_t at = w.head;
            while (!w.slots[at % kWindowMax].used)
                at = (at + 1u) & 0xFFFu;
            advance(w, at);
            w.slots[at % kWindowMax].whole = true;
            release_ready(w);
            w.gap_us = now_us;
        }
    }

    /* A data frame. */
    void receive(const Frame &f, uint64_t now_us) noexcept {
        if (!deliver_) return;
        Head h{};
        Bytes body{};
        if (!read_head(f, h, body)) return void(++drops_.bad);
        if (h.null) return;
        if (!same(h.sender, bssid_, 6u) || (!h.group && !same(h.receiver, own_, 6u)))
            return void(++drops_.foreign);
        if (!permitted(f, h, body)) return void(++drops_.plain);
        if (h.group) return group(f, h, body);

        const unsigned tid = h.qos ? h.tid : 8u;
        Window &w = windows_[tid];
        const bool more_parts = f.part == Part::First || f.part == Part::Middle;
        /* The other parts of an aggregate that the chip has taken apart carry the number of the first. */
        if (f.part == Part::Middle || f.part == Part::Last) {
            if (!w.parts_open || h.sequence != w.parts_of) return void(++drops_.twice);
            w.parts_open = more_parts;
            Slot *const s = w.active ? find(w, h.sequence) : nullptr;
            if (s) {
                store(*s, f, h, body);
                s->whole = !more_parts;
                release_ready(w);
            } else {
                hand_over(f, h, body, w.parts_number);
            }
            return;
        }
        if (w.parts_open) { /* the last part was lost */
            w.parts_open = false;
            if (Slot *const s = find(w, w.parts_of)) s->whole = true;
        }

        if (h.more_fragments || h.fragment != 0u) return fragment(f, h, body, tid);

        if (!w.active) {
            if (h.retry && w.seen && w.last == h.sequence) return void(++drops_.twice);
            w.seen = true;
            w.last = h.sequence;
            if (!fresh(f, tid)) return void(++drops_.replayed);
            open_parts(w, f, h, more_parts);
            hand_over(f, h, body, f.number);
            return;
        }
        if (earlier(h.sequence, w.head)) return void(++drops_.late);
        const uint32_t ahead = (h.sequence - w.head) & 0xFFFu;
        if (ahead >= w.size) advance(w, (h.sequence - w.size + 1u) & 0xFFFu);
        Slot &s = w.slots[h.sequence % kWindowMax];
        if (s.used) return void(++drops_.twice);
        if (w.count == 0u) w.gap_us = now_us;
        s = {true, !more_parts, static_cast<uint16_t>(h.sequence), f.number, f.decrypted, kNone, kNone};
        ++w.count;
        open_parts(w, f, h, more_parts);
        store(s, f, h, body);
        const uint32_t before = w.head;
        release_ready(w);
        if (w.head != before) w.gap_us = now_us;
    }

  private:
    static constexpr int16_t kNone = -1;
    static constexpr unsigned kStored = 192u;

    struct Stored {
        int16_t next;
        uint16_t bytes;
        uint8_t data[kEthernetMax];
    };
    struct Slot {
        bool used, whole; /* whole: all parts are here */
        uint16_t sequence;
        uint64_t number;
        bool decrypted;
        int16_t first, last;
    };
    struct Window {
        bool active, seen, parts_open;
        uint8_t size, count;
        uint32_t head, last, parts_of;
        uint64_t parts_number, gap_us;
        Slot slots[kWindowMax];
    };
    struct Head {
        const uint8_t *receiver, *sender; /* on the air */
        uint8_t destination[6], source[6];
        uint32_t sequence;
        uint8_t tid, fragment;
        bool ethernet, qos, aggregate, retry, more_fragments, group, null;
    };
    struct Fragment {
        bool active, decrypted;
        uint8_t next, key;
        uint8_t tid;
        uint32_t sequence, bytes;
        uint64_t number;
        uint8_t destination[6], source[6];
    };

    bool read_head(const Frame &f, Head &h, Bytes &body) noexcept {
        const uint8_t *p = f.data.data;
        uint32_t control = 0u, sequence = 0u, qos = 0u;
        if (f.ethernet) {
            if (f.data.count < 14u) return false;
            h.ethernet = true;
            copy(h.destination, p, 6u);
            copy(h.source, p + 6, 6u);
            /* Without the group of fields that keeps the header nothing says who sent it, or in which order. */
            if (!f.head) return false;
            control = le16(f.head);
            h.sender = f.head + 2;
            sequence = le16(f.head + 8);
            qos = le16(f.head + 10);
            /* Not the same as a group address in the Ethernet header: access points also send copies to each. */
            h.group = !f.unicast;
            h.receiver = h.group ? p : own_;
            body = f.data;
        } else {
            if (f.data.count < 24u) return false;
            control = le16(p);
            sequence = le16(p + 22);
            h.receiver = p + 4;
            h.sender = p + 10;
            h.group = (p[4] & 1u) != 0u;
            uint32_t bytes = 24u;
            if ((control & 0x80u) != 0u) {
                if (f.data.count < 26u) return false;
                qos = le16(p + 24);
                bytes = (control & 0x8000u) != 0u ? 30u : 26u;
            }
            copy(h.destination, p + 4, 6u);
            copy(h.source, p + 16, 6u);
            if (f.part != Part::Whole) bytes += 2u; /* filler that puts the content on a multiple of four */
            if (f.data.count < bytes) return false;
            body = {p + bytes, f.data.count - bytes};
        }
        /* A data frame of version 0, from an access point to us. */
        if ((control & 0x0Fu) != 0x08u || (control & 0x0300u) != 0x0200u) return false;
        h.null = (control & 0x40u) != 0u;
        h.qos = (control & 0x80u) != 0u;
        h.tid = h.qos ? static_cast<uint8_t>(qos & 7u) : 0u;
        h.aggregate = h.qos && !f.ethernet && (qos & 0x80u) != 0u;
        h.retry = (control & 0x0800u) != 0u;
        h.more_fragments = (control & 0x0400u) != 0u;
        h.sequence = sequence >> 4;
        h.fragment = static_cast<uint8_t>(sequence & 0xFu);
        return true;
    }

    /* An encrypted network takes nothing unencrypted, except the handshake before there is a key. */
    bool permitted(const Frame &f, const Head &h, Bytes body) const noexcept {
        if (open_) return !f.protected_frame;
        if (f.decrypted) return h.group ? group_present_[f.key & 3u] : keyed_;
        if (f.protected_frame || keyed_ || h.group || h.aggregate || h.more_fragments || h.fragment != 0u ||
            f.part != Part::Whole)
            return false;
        if (h.ethernet) return body.data[12] == 0x88u && body.data[13] == 0x8Eu;
        return body.count >= 8u && snap(body.data) && body.data[6] == 0x88u && body.data[7] == 0x8Eu;
    }

    bool fresh(const Frame &f, unsigned tid) noexcept { return fresh(f.decrypted, f.number, tid); }
    bool fresh(bool decrypted, uint64_t number, unsigned tid) noexcept {
        if (!decrypted) return true;
        if (number <= numbers_[tid]) return false;
        numbers_[tid] = number;
        return true;
    }

    void group(const Frame &f, const Head &h, Bytes body) noexcept {
        if (h.more_fragments || h.fragment != 0u || h.aggregate) return void(++drops_.bad);
        if (h.retry && group_seen_ && group_last_ == h.sequence) return void(++drops_.twice);
        group_seen_ = true;
        group_last_ = h.sequence;
        if (f.decrypted) {
            uint64_t &last = group_numbers_[f.key & 3u];
            if (f.number <= last) return void(++drops_.replayed);
            last = f.number;
        }
        convert(f, h, body, [&](Bytes frame) { deliver_(context_, frame); });
    }

    void open_parts(Window &w, const Frame &f, const Head &h, bool open) noexcept {
        w.parts_open = open;
        w.parts_of = h.sequence;
        w.parts_number = f.number;
    }

    void hand_over(const Frame &f, const Head &h, Bytes body, uint64_t number) noexcept {
        if (f.decrypted && f.number != number) return void(++drops_.replayed);
        convert(f, h, body, [&](Bytes frame) { deliver_(context_, frame); });
    }

    /* --- reordering --- */

    static Slot *find(Window &w, uint32_t sequence) noexcept {
        Slot &s = w.slots[sequence % kWindowMax];
        return s.used && s.sequence == sequence ? &s : nullptr;
    }
    void store(Slot &s, const Frame &f, const Head &h, Bytes body) noexcept {
        if (f.decrypted != s.decrypted || f.number != s.number) return void(++drops_.replayed);
        convert(f, h, body, [&](Bytes frame) {
            const int16_t n = free_;
            if (n == kNone) return void(++drops_.no_room);
            Stored &to = stored_[n];
            free_ = to.next;
            to.next = kNone;
            to.bytes = static_cast<uint16_t>(frame.count);
            copy(to.data, frame.data, frame.count);
            (s.first == kNone ? s.first : stored_[s.last].next) = n;
            s.last = n;
        });
    }
    void release(Window &w, Slot &s) noexcept {
        const unsigned tid = static_cast<unsigned>(&w - windows_);
        /* Packet numbers rise in the order of sending, so they are checked here and not on arrival. */
        const bool good = fresh(s.decrypted, s.number, tid);
        if (!good) ++drops_.replayed;
        for (int16_t n = s.first; n != kNone;) {
            Stored &frame = stored_[n];
            if (good) deliver_(context_, {frame.data, frame.bytes});
            const int16_t next = frame.next;
            frame.next = free_;
            free_ = n;
            n = next;
        }
        s = {};
        --w.count;
    }
    /* Moves the start of the window to `head`; what lies before it goes out. */
    void advance(Window &w, uint32_t head) noexcept {
        for (unsigned i = 0u; w.head != head && i < kWindowMax && w.count != 0u; ++i) {
            Slot &s = w.slots[w.head % kWindowMax];
            if (s.used) release(w, s);
            w.head = (w.head + 1u) & 0xFFFu;
        }
        w.head = head;
    }
    void release_ready(Window &w) noexcept {
        for (;;) {
            Slot &s = w.slots[w.head % kWindowMax];
            if (!s.used || !s.whole) return;
            release(w, s);
            w.head = (w.head + 1u) & 0xFFFu;
        }
    }
    void flush(Window &w) noexcept {
        for (unsigned i = 0u; i < kWindowMax && w.count != 0u; ++i) {
            Slot &s = w.slots[(w.head + i) % kWindowMax];
            if (s.used) release(w, s);
        }
        w.parts_open = false;
    }

    /* --- fragments: one frame at a time --- */

    void fragment(const Frame &f, const Head &h, Bytes body, unsigned tid) noexcept {
        if (h.ethernet || h.aggregate) return void(++drops_.bad);
        Fragment &a = fragment_;
        if (h.fragment == 0u) {
            if (h.retry && a.active && a.sequence == h.sequence && a.tid == tid) return void(++drops_.twice);
            if (!fresh(f, tid)) return void(++drops_.replayed);
            a = {true, f.decrypted, 1u, f.key, static_cast<uint8_t>(tid), h.sequence, 0u, f.number, {}, {}};
            copy(a.destination, h.destination, 6u);
            copy(a.source, h.source, 6u);
        } else {
            if (!a.active || a.sequence != h.sequence || a.tid != tid || a.next != h.fragment ||
                a.decrypted != f.decrypted || (f.decrypted && (a.key != f.key || f.number != a.number + 1u)))
                return void(++drops_.bad); /* a repeated one ends here too; it changes nothing */
            ++a.next;
            a.number = f.number;
            if (f.decrypted) numbers_[tid] = f.number;
        }
        if (body.count > kFragmentsMax - a.bytes) {
            a.active = false;
            return void(++drops_.bad);
        }
        copy(joined_ + a.bytes, body.data, body.count);
        a.bytes += body.count;
        if (h.more_fragments) return;
        a.active = false;
        one(a.destination, a.source, {joined_, a.bytes}, [&](Bytes frame) { deliver_(context_, frame); });
    }

    /* --- 802.11 to Ethernet --- */

    static bool snap(const uint8_t *p) noexcept {
        const uint8_t rfc1042[6] = {0xAAu, 0xAAu, 3u, 0u, 0u, 0u};
        return same(p, rfc1042, 6u);
    }

    template <class Out> void convert(const Frame &f, const Head &h, Bytes body, Out out) noexcept {
        if (h.ethernet) return finish(body, out);
        if (!h.aggregate) return one(h.destination, h.source, body, out);
        /* A normal frame whose flag was changed to "aggregate" begins like this. */
        if (f.part != Part::Middle && f.part != Part::Last && body.count >= 6u && snap(body.data))
            return void(++drops_.bad);
        while (body.count >= 14u) {
            const uint32_t bytes = static_cast<uint32_t>(body.data[12]) << 8 | body.data[13];
            if (bytes > body.count - 14u) return void(++drops_.bad);
            one(body.data, body.data + 6, {body.data + 14, bytes}, out);
            const uint32_t step = (14u + bytes + 3u) & ~3u;
            if (step >= body.count) return;
            body = {body.data + step, body.count - step};
        }
    }

    template <class Out>
    void one(const uint8_t *destination, const uint8_t *source, Bytes body, Out out) noexcept {
        const uint8_t tunnel[6] = {0xAAu, 0xAAu, 3u, 0u, 0u, 0xF8u};
        uint32_t skip = 0u;
        if (body.count >= 8u && (snap(body.data) || same(body.data, tunnel, 6u))) skip = 6u;
        const uint32_t rest = body.count - skip, length = skip != 0u ? 0u : 2u;
        if (rest < 2u || 12u + length + rest > kEthernetMax) return void(++drops_.bad);
        copy(ethernet_, destination, 6u);
        copy(ethernet_ + 6, source, 6u);
        if (length != 0u) {
            ethernet_[12] = static_cast<uint8_t>(body.count >> 8);
            ethernet_[13] = static_cast<uint8_t>(body.count);
        }
        copy(ethernet_ + 12 + length, body.data + skip, rest);
        finish({ethernet_, 12u + length + rest}, out);
    }

    template <class Out> void finish(Bytes frame, Out out) noexcept {
        if (frame.count < 14u || frame.count > kEthernetMax) return void(++drops_.bad);
        const bool to_us = (frame.data[0] & 1u) != 0u || same(frame.data, own_, 6u);
        if (!to_us || same(frame.data + 6, own_, 6u) || (frame.data[6] & 1u) != 0u)
            return void(++drops_.foreign);
        out(frame);
    }

    uint8_t own_[6] = {}, bssid_[6] = {};
    bool open_ = false, keyed_ = false, group_seen_ = false;
    bool group_present_[4] = {};
    uint32_t group_last_ = 0u;
    uint64_t numbers_[kTids] = {}, group_numbers_[4] = {};
    Deliver deliver_ = nullptr;
    void *context_ = nullptr;
    ReceiveDrops drops_{};
    int16_t free_ = kNone;
    Fragment fragment_{};
    Window windows_[kTids] = {};
    Stored stored_[kStored];
    uint8_t joined_[kFragmentsMax];
    uint8_t ethernet_[kEthernetMax];
};

} // namespace malum::mt6893_wifi
