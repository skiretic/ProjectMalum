// SPDX-License-Identifier: MIT
#include "bt_sim_devices.hpp"

#include "hot_memory.hpp"
#include "wifi_native_wpa2.hpp"

namespace malum::bt::sim {

namespace {

uint16_t get16(const uint8_t *from) noexcept {
    return static_cast<uint16_t>(from[0] | from[1] << 8);
}
void put16(uint8_t *to, uint32_t value) noexcept {
    to[0] = static_cast<uint8_t>(value);
    to[1] = static_cast<uint8_t>(value >> 8);
}
uint16_t get16_big(const uint8_t *from) noexcept {
    return static_cast<uint16_t>(from[0] << 8 | from[1]);
}
void put16_big(uint8_t *to, uint32_t value) noexcept {
    to[0] = static_cast<uint8_t>(value >> 8);
    to[1] = static_cast<uint8_t>(value);
}

constexpr uint16_t kSignal = 1, kAttributes = 4, kSecurity = 6;
constexpr uint16_t kService[3]{0x0001, 0x0011, 0x0013}; // Service records, HID control, HID interrupt.
constexpr uint16_t kFirstChannel = 0x0040;
constexpr uint32_t kOurMtu = 672;

// A keyboard with the eight-byte report of the USB HID specification, appendix B, as report 1.
constexpr uint8_t kReportMap[]{
    0x05, 0x01, 0x09, 0x06, 0xa1, 0x01, 0x85, 0x01, 0x05, 0x07, 0x19, 0xe0, 0x29, 0xe7, 0x15, 0x00, 0x25,
    0x01, 0x75, 0x01, 0x95, 0x08, 0x81, 0x02, 0x95, 0x01, 0x75, 0x08, 0x81, 0x01, 0x95, 0x05, 0x75, 0x01,
    0x05, 0x08, 0x19, 0x01, 0x29, 0x05, 0x91, 0x02, 0x95, 0x01, 0x75, 0x03, 0x91, 0x01, 0x95, 0x06, 0x75,
    0x08, 0x15, 0x00, 0x25, 0x65, 0x05, 0x07, 0x19, 0x00, 0x29, 0x65, 0x81, 0x00, 0xc0,
};

/* The service records, as lists of attribute and value (Vol 3 Part B 3). Written once, by hand. */
class Record {
  public:
    void number(uint16_t id, uint32_t value, uint32_t bytes) noexcept {
        attribute(id);
        raw_number(0x08, value, bytes);
    }
    void flag(uint16_t id, bool on) noexcept {
        attribute(id);
        byte(0x28);
        byte(on);
    }
    void text(uint16_t id, const char *value) noexcept {
        attribute(id);
        uint32_t count = 0;
        while (value[count])
            ++count;
        byte(0x25);
        byte(static_cast<uint8_t>(count));
        for (uint32_t i = 0; i < count; ++i)
            byte(static_cast<uint8_t>(value[i]));
    }
    void attribute(uint16_t id) noexcept { raw_number(0x08, id, 2); }
    void uuid(uint16_t value) noexcept { raw_number(0x18, value, 2); }
    void raw_number(uint8_t type, uint32_t value, uint32_t bytes) noexcept {
        byte(static_cast<uint8_t>(type | (bytes == 1 ? 0 : bytes == 2 ? 1 : 2)));
        while (bytes--)
            byte(static_cast<uint8_t>(value >> 8 * bytes));
    }
    uint32_t open() noexcept { // A list of up to 255 bytes; close() fills in its size.
        byte(0x35);
        byte(0);
        return size;
    }
    void close(uint32_t at) noexcept { data[at - 1] = static_cast<uint8_t>(size - at); }
    void byte(uint8_t value) noexcept {
        if (size < sizeof(data)) data[size++] = value;
    }
    uint8_t data[512];
    uint32_t size{};
};

void protocols(Record &r, uint16_t id, uint16_t channel, uint16_t above, bool nested) noexcept {
    r.attribute(id);
    const uint32_t outer = nested ? r.open() : 0;
    const uint32_t list = r.open(), l2cap = r.open();
    r.uuid(0x0100);
    r.raw_number(0x08, channel, 2);
    r.close(l2cap);
    const uint32_t upper = r.open();
    r.uuid(above);
    r.close(upper);
    r.close(list);
    if (nested) r.close(outer);
}
void classes(Record &r, uint16_t uuid) noexcept {
    r.attribute(1);
    const uint32_t list = r.open();
    r.uuid(uuid);
    r.close(list);
}
void groups(Record &r) noexcept {
    r.attribute(5);
    const uint32_t list = r.open();
    r.uuid(0x1002);
    r.close(list);
}
void profile(Record &r, uint16_t uuid, uint16_t version) noexcept {
    r.attribute(9);
    const uint32_t list = r.open(), one = r.open();
    r.uuid(uuid);
    r.raw_number(0x08, version, 2);
    r.close(one);
    r.close(list);
}

constexpr uint32_t kKeyboardRecord = 0x10001, kIdentityRecord = 0x10002;

void keyboard_record(Record &r) noexcept {
    r.number(0, kKeyboardRecord, 4);
    classes(r, 0x1124);
    protocols(r, 4, 0x11, 0x0011, false);
    groups(r);
    r.attribute(6); // English, UTF-8, names from 0x100.
    uint32_t list = r.open();
    r.raw_number(0x08, 0x656e, 2);
    r.raw_number(0x08, 0x006a, 2);
    r.raw_number(0x08, 0x0100, 2);
    r.close(list);
    profile(r, 0x1124, 0x0101);
    protocols(r, 0x0d, 0x13, 0x0011, true);
    r.text(0x100, "Malum Keyboard");
    r.number(0x200, 0x0100, 2);
    r.number(0x201, 0x0111, 2);
    r.number(0x202, 0x40, 1); // A keyboard.
    r.number(0x203, 0, 1);
    r.flag(0x204, true); // Can be plugged in virtually, and calls again by itself.
    r.flag(0x205, true);
    r.attribute(0x206);
    list = r.open();
    const uint32_t map = r.open();
    r.raw_number(0x08, 0x22, 1);
    r.byte(0x25);
    r.byte(sizeof(kReportMap));
    for (const uint8_t b : kReportMap)
        r.byte(b);
    r.close(map);
    r.close(list);
    r.attribute(0x207);
    list = r.open();
    const uint32_t language = r.open();
    r.raw_number(0x08, 0x0409, 2);
    r.raw_number(0x08, 0x0100, 2);
    r.close(language);
    r.close(list);
    r.flag(0x20d, true);
    r.flag(0x20e, true); // Boot protocol.
}
void identity_record(Record &r) noexcept {
    r.number(0, kIdentityRecord, 4);
    classes(r, 0x1200);
    groups(r);
    profile(r, 0x1200, 0x0103);
    r.number(0x200, 0x0103, 2);
    r.number(0x201, 0xffff, 2); // No company's.
    r.number(0x202, 0x0001, 2);
    r.number(0x203, 0x0100, 2);
    r.flag(0x204, true);
    r.number(0x205, 1, 2);
}

/* The size of the element at `at`, header included. 0: broken. */
uint32_t element_bytes(const uint8_t *at, uint32_t left) noexcept {
    if (!left) return 0;
    const uint32_t kind = at[0] & 7u;
    uint32_t bytes = 0;
    if (kind <= 4)
        bytes = at[0] ? 1 + (1u << kind) : 1;
    else if (kind == 5 && left >= 2)
        bytes = 2u + at[1];
    else if (kind == 6 && left >= 3)
        bytes = 3u + get16_big(at + 1);
    return bytes <= left ? bytes : 0;
}
uint32_t element_header(const uint8_t *at) noexcept {
    const uint32_t kind = at[0] & 7u;
    return kind <= 4 ? 1 : kind - 3;
}

/* Are all services of the search pattern in this record? */
bool matches(const uint8_t *pattern, uint32_t bytes, uint16_t service) noexcept {
    for (uint32_t i = element_header(pattern); i < bytes;) {
        const uint32_t size = element_bytes(pattern + i, bytes - i);
        if (!size || pattern[i] >> 3 != 3) return false;
        const uint8_t *uuid = pattern + i + 1;
        const uint16_t value = size == 3 ? get16_big(uuid) : get16_big(uuid + 2);
        if (value != service && value != 0x1002 && value != 0x0100 && !(value == 0x0011 && service == 0x1124))
            return false;
        i += size;
    }
    return true;
}
bool wanted(const uint8_t *list, uint32_t bytes, uint16_t id) noexcept {
    for (uint32_t i = element_header(list); i < bytes;) {
        const uint32_t size = element_bytes(list + i, bytes - i);
        if (size == 3 && get16_big(list + i + 1) == id) return true;
        if (size == 5 && get16_big(list + i + 1) <= id && id <= get16_big(list + i + 3)) return true;
        if (!size) return false;
        i += size;
    }
    return false;
}

/* Appends the wanted attributes of `r` as one list. */
void select(const Record &r, const uint8_t *list, uint32_t bytes, Record &out) noexcept {
    out.byte(0x36);
    const uint32_t at = out.size;
    out.byte(0);
    out.byte(0);
    for (uint32_t i = 0; i + 3 < r.size;) {
        const uint32_t value = element_bytes(r.data + i + 3, r.size - i - 3);
        if (!value) break;
        if (wanted(list, bytes, get16_big(r.data + i + 1)))
            for (uint32_t k = 0; k < 3 + value; ++k)
                out.byte(r.data[i + k]);
        i += 3 + value;
    }
    put16_big(out.data + at, out.size - at - 2);
}

} // namespace

void aes_little_endian(const uint8_t *key, const uint8_t *in, uint8_t *out) noexcept {
    uint8_t k[16], block[16];
    for (unsigned i = 0; i < 16; ++i) {
        k[i] = key[15 - i];
        block[i] = in[15 - i];
    }
    wifi_native::native::aes128_encrypt_block(k, block, block);
    for (unsigned i = 0; i < 16; ++i)
        out[i] = block[15 - i];
}

// ---- The keyboard

void Keyboard::connect(const Wire &wire, bool ours) noexcept {
    mem_zero(this, sizeof(*this));
    wire_ = wire;
    ours_ = ours;
}

void Keyboard::answer(uint8_t code, uint8_t id, const uint8_t *data, uint32_t bytes) noexcept {
    uint8_t out[4 + 64]{code, id};
    put16(out + 2, bytes);
    mem_copy(out + 4, data, bytes);
    wire_.send(wire_.context, kSignal, out, 4 + bytes);
}

void Keyboard::configure(uint32_t which) noexcept {
    if (open_[which].asked) return;
    open_[which].asked = true;
    uint8_t out[8]{};
    put16(out, open_[which].theirs);
    out[4] = 1; // The longest packet that the keyboard takes.
    out[5] = 2;
    put16(out + 6, kOurMtu);
    answer(4, ++next_id_, out, sizeof(out));
}

void Keyboard::call(uint32_t which) noexcept {
    called_[which] = true;
    uint8_t out[4];
    put16(out, kService[which]);
    put16(out + 2, kFirstChannel + which);
    answer(2, static_cast<uint8_t>(0x40 + which), out, sizeof(out));
}

void Keyboard::signal(const uint8_t *data, uint32_t bytes) noexcept {
    while (bytes >= 4 && 4u + get16(data + 2) <= bytes) {
        const uint8_t code = data[0], id = data[1];
        const uint32_t count = get16(data + 2);
        const uint8_t *in = data + 4;
        uint8_t out[12]{};
        const uint32_t local = count >= 2 ? get16(in) - kFirstChannel : 99u;
        switch (code) {
        case 1:
            wire_.say("macOS rejected a command of the keyboard", count >= 2 ? get16(in) : 0);
            break;
        case 2: { // Connect: service, their channel.
            if (count < 4) break;
            uint32_t which = 0;
            while (which < 3 && kService[which] != get16(in))
                ++which;
            put16(out + 2, get16(in + 2));
            if (which == 3) {
                put16(out + 4, 2);
            } else if (which && !encrypted_) {
                put16(out + 4, 3); // Real keyboards do not listen on an open link either.
                wire_.say("a HID channel without encryption, refused", kService[which]);
            } else {
                open_[which] = {get16(in + 2), kOurMtu, true, false, false, false};
                put16(out, kFirstChannel + which);
                wire_.say("channel opened by macOS for service", kService[which]);
            }
            answer(3, id, out, 8);
            if (which < 3 && open_[which].used) configure(which);
            break;
        }
        case 3: { // The answer to call(): our channel is the second value.
            if (count < 8) break;
            const uint32_t which = get16(in + 2) - kFirstChannel;
            if (which > 2 || get16(in + 4) == 1) break; // 1: wait.
            if (get16(in + 4)) {
                wire_.say("macOS refused a channel, result", get16(in + 4));
                break;
            }
            open_[which] = {get16(in), kOurMtu, true, false, false, false};
            wire_.say("macOS accepted the channel for service", kService[which]);
            configure(which);
            break;
        }
        case 4: { // Configure our end. The only option that matters here is the size.
            if (count < 4 || local > 2 || !open_[local].used) break;
            for (uint32_t i = 4; i + 2 <= count; i += 2u + in[i + 1])
                if ((in[i] & 0x7f) == 1 && i + 4 <= count) open_[local].mtu = get16(in + i + 2);
            put16(out, open_[local].theirs);
            put16(out + 2, get16(in + 2) & 1);
            answer(5, id, out, 6);
            if (!(get16(in + 2) & 1)) open_[local].configured_in = true;
            configure(local);
            break;
        }
        case 5:
            if (count < 6 || local > 2) break;
            if (get16(in + 4))
                wire_.say("macOS refused the channel's settings, result", get16(in + 4));
            else
                open_[local].configured_out = true;
            break;
        case 6:
            if (count < 4 || local > 2) break;
            open_[local].used = false;
            mem_copy(out, in, 4);
            answer(7, id, out, 4);
            wire_.say("channel closed by macOS for service", kService[local]);
            break;
        case 8:
            answer(9, id, nullptr, 0);
            break;
        case 10: // Extended features: none. Fixed channels: signalling only.
            if (count < 2) break;
            mem_copy(out, in, 2);
            if (get16(in) == 2) answer(11, id, out, 8);
            if (get16(in) == 3) {
                out[4] = 2;
                answer(11, id, out, 12);
            }
            if (get16(in) != 2 && get16(in) != 3) {
                put16(out + 2, 1);
                answer(11, id, out, 4);
            }
            break;
        case 7:
        case 9:
        case 11:
            break;
        default:
            answer(1, id, out, 2);
        }
        data += 4 + count;
        bytes -= 4 + count;
    }
}

void Keyboard::records(const uint8_t *data, uint32_t bytes) noexcept {
    // Header: kind, transaction, length. Then the request; its last part continues an earlier answer.
    if (bytes < 5) return;
    uint8_t out[kOurMtu]{};
    out[1] = data[1];
    out[2] = data[2];
    const auto finish = [&](uint8_t kind, uint32_t count) {
        out[0] = kind;
        put16_big(out + 3, count);
        wire_.send(wire_.context, open_[0].theirs, out, 5 + count);
    };
    const auto broken = [&] {
        put16_big(out + 5, 3);
        finish(1, 2);
    };
    const uint8_t *in = data + 5, *end = data + bytes;
    const uint8_t kind = data[0];
    if (kind != 2 && kind != 4 && kind != 6) return broken();
    const uint8_t *pattern = in;
    uint32_t pattern_bytes = 0;
    if (kind == 4) {
        if (end - in < 6) return broken();
    } else {
        pattern_bytes = element_bytes(in, static_cast<uint32_t>(end - in));
        if (!pattern_bytes || pattern[0] >> 3 != 6) return broken();
    }
    in += kind == 4 ? 4 : pattern_bytes;
    if (end - in < 3) return broken();
    const uint32_t most = get16_big(in);
    in += 2;
    Record keyboard, identity, all;
    keyboard_record(keyboard);
    identity_record(identity);
    if (kind == 2) {
        uint32_t found = 0;
        for (uint32_t record = kKeyboardRecord; record <= kIdentityRecord; ++record) {
            if (!matches(pattern, pattern_bytes, record == kKeyboardRecord ? 0x1124 : 0x1200) ||
                found == most)
                continue;
            put16_big(out + 9 + 4 * found, record >> 16);
            put16_big(out + 11 + 4 * found++, record);
        }
        put16_big(out + 5, found);
        put16_big(out + 7, found);
        return finish(3, 4 + 4 * found + 1);
    }
    const uint32_t list_bytes = element_bytes(in, static_cast<uint32_t>(end - in));
    if (!list_bytes || in[0] >> 3 != 6 || end - in < static_cast<int32_t>(list_bytes) + 1) return broken();
    const uint8_t *list = in, *more = in + list_bytes;
    if (kind == 4) {
        const uint32_t record = static_cast<uint32_t>(get16_big(pattern)) << 16 | get16_big(pattern + 2);
        if (record != kKeyboardRecord && record != kIdentityRecord) {
            put16_big(out + 5, 2);
            return finish(1, 2);
        }
        select(record == kKeyboardRecord ? keyboard : identity, list, list_bytes, all);
    } else {
        all.byte(0x36);
        all.byte(0);
        all.byte(0);
        if (matches(pattern, pattern_bytes, 0x1124)) select(keyboard, list, list_bytes, all);
        if (matches(pattern, pattern_bytes, 0x1200)) select(identity, list, list_bytes, all);
        put16_big(all.data + 1, all.size - 3);
    }
    // In pieces, if macOS or the channel takes less than all of it.
    const uint32_t from = more[0] == 2 && end - more >= 3 ? get16_big(more + 1) : 0;
    if ((more[0] && more[0] != 2) || from > all.size) return broken();
    const uint32_t mtu = open_[0].mtu < sizeof(out) ? open_[0].mtu : sizeof(out);
    uint32_t count = all.size - from;
    if (count > most) count = most;
    if (count > mtu - 10) count = mtu - 10;
    put16_big(out + 5, count);
    mem_copy(out + 7, all.data + from, count);
    if (from + count == all.size) return finish(static_cast<uint8_t>(kind + 1), 2 + count + 1);
    out[7 + count] = 2;
    put16_big(out + 8 + count, from + count);
    finish(static_cast<uint8_t>(kind + 1), 2 + count + 3);
}

void Keyboard::receive(uint16_t channel, const uint8_t *data, uint32_t bytes) noexcept {
    if (channel == kSignal) return signal(data, bytes);
    const uint32_t which = channel - kFirstChannel;
    if (which > 2 || !open_[which].used || !bytes) return wire_.say("data for no channel", channel);
    if (which == 0) return records(data, bytes);
    if (which == 2) return; // Reports for the lights.
    const uint8_t kind = data[0] >> 4;
    if (kind == 1 && (data[0] & 15) == 5) return wire_.say("macOS unplugged the keyboard for good", 0);
    // Set report, protocol and idle: done. Everything else is not supported.
    const uint8_t handshake = kind == 5 || kind == 7 || kind == 9 ? 0 : 3;
    if (kind != 1) wire_.send(wire_.context, open_[1].theirs, &handshake, 1);
}

void Keyboard::tick(uint64_t now) noexcept {
    // The caller opens the first channel at once, and that makes macOS ask for the key. Until then macOS says "wait".
    if (ours_) {
        if (!called_[1]) call(1);
        if (!called_[2] && open_[1].ready()) call(2);
    }
    constexpr uint32_t kStrokes = 2 * (sizeof(kTyped) - 1);
    if (!listening() || typed_ == kStrokes) return;
    if (!next_us_) {
        next_us_ = now + 3000000;
        wire_.say("macOS listens to the keyboard", 0);
    }
    if (now < next_us_) return;
    next_us_ = now + 60000;
    uint8_t report[10]{0xa1, 1}; // Input, report 1: modifiers, reserved, six keys.
    if (!(typed_ & 1)) report[4] = static_cast<uint8_t>(kTyped[typed_ / 2] - 'a' + 4);
    wire_.send(wire_.context, open_[2].theirs, report, sizeof(report));
    if (++typed_ == kStrokes) wire_.say("the keyboard has typed letters", kStrokes / 2);
}

// ---- The sensor

namespace {

/* Its attributes: handles 1 to kAttributeCount. */
struct Attribute {
    uint16_t type, value; // For services and characteristics, value is the UUID of what they describe.
    uint8_t access;       // Characteristics: 0x02 can be read, 0x10 notifies.
};
constexpr Attribute kTable[]{
    {0x2800, 0x1800, 0}, {0x2803, 0x2a00, 0x02}, {0x2a00, 0, 0},      {0x2803, 0x2a01, 0x02},
    {0x2a01, 0, 0},      {0x2800, 0x1801, 0},    {0x2800, 0x180f, 0}, {0x2803, 0x2a19, 0x12},
    {0x2a19, 0, 0},      {0x2902, 0, 0},         {0x2800, 0x180a, 0}, {0x2803, 0x2a29, 0x02},
    {0x2a29, 0, 0},
};
constexpr uint32_t kAttributeCount = sizeof(kTable) / sizeof(kTable[0]);
constexpr uint16_t kBatteryLevel = 9, kBatterySwitch = 10;

constexpr uint8_t kBadHandle = 0x01, kNotReadable = 0x02, kNotWritable = 0x03, kBadRequest = 0x04,
                  kNotPaired = 0x05, kNotSupported = 0x06, kBadOffset = 0x07, kNotFound = 0x0a,
                  kBadGroup = 0x10;

uint16_t group_end(uint32_t handle) noexcept {
    while (handle < kAttributeCount && kTable[handle].type != 0x2800)
        ++handle;
    return static_cast<uint16_t>(handle);
}

} // namespace

void Sensor::connect(const Wire &wire, const uint8_t (&host)[6], uint8_t host_type, const uint8_t (&own)[6],
                     void (*random)(uint8_t *, uint32_t)) noexcept {
    mem_zero(this, sizeof(*this));
    wire_ = wire;
    random_fill_ = random;
    mem_copy(host_, host, 6);
    mem_copy(own_, own, 6);
    host_type_ = host_type;
    mtu_ = 23;
    level_ = 87;
}

void Sensor::refuse(uint8_t request, uint16_t handle, uint8_t why) noexcept {
    uint8_t out[5]{1, request};
    put16(out + 2, handle);
    out[4] = why;
    wire_.send(wire_.context, kAttributes, out, sizeof(out));
}

void Sensor::attribute(const uint8_t *in, uint32_t bytes) noexcept {
    uint8_t out[247]{};
    // The value of an attribute, and why it cannot be read.
    const auto value = [&](uint32_t handle, uint8_t *to, uint32_t &count) -> uint8_t {
        const auto &a = kTable[handle - 1];
        const auto text = [&](const char *s) {
            for (count = 0; s[count]; ++count)
                to[count] = static_cast<uint8_t>(s[count]);
        };
        count = 0;
        switch (a.type) {
        case 0x2800:
            put16(to, a.value);
            count = 2;
            break;
        case 0x2803:
            to[0] = a.access;
            put16(to + 1, handle + 1);
            put16(to + 3, a.value);
            count = 5;
            break;
        case 0x2a00:
            text("Malum Sensor");
            break;
        case 0x2a01:
            put16(to, 0x0540); // A generic sensor.
            count = 2;
            break;
        case 0x2a29:
            text("Malum");
            break;
        case 0x2a19: // The secret that needs pairing.
            if (!encrypted_) return kNotPaired;
            to[0] = level_;
            count = 1;
            break;
        case 0x2902:
            put16(to, notify_);
            count = 2;
            break;
        default:
            return kNotReadable;
        }
        return 0;
    };
    const auto send = [&](uint32_t count) { wire_.send(wire_.context, kAttributes, out, count); };
    const uint8_t op = in[0];
    uint16_t first = bytes >= 3 ? get16(in + 1) : 0;
    const uint16_t last = bytes >= 5 ? get16(in + 3) : 0;
    const bool ranged = op == 4 || op == 6 || op == 8 || op == 0x10;
    if (ranged && (bytes < 5 || !first || first > last))
        return refuse(op, first, bytes < 5 ? kBadRequest : kBadHandle);
    switch (op) {
    case 2: {
        if (bytes < 3) return refuse(op, 0, kBadRequest);
        out[0] = 3;
        put16(out + 1, sizeof(out));
        send(3); // Still with the old size.
        const uint16_t theirs = first < 23 ? 23 : first;
        mtu_ = theirs < sizeof(out) ? theirs : sizeof(out);
        return;
    }
    case 4: { // Which attributes are there?
        out[0] = 5;
        out[1] = 1;
        uint32_t count = 2;
        for (uint32_t h = first; h <= last && h <= kAttributeCount && count + 4 <= mtu_; ++h, count += 4) {
            put16(out + count, h);
            put16(out + count + 2, kTable[h - 1].type);
        }
        return count > 2 ? send(count) : refuse(op, first, kNotFound);
    }
    case 6: { // Services with this UUID.
        if (bytes < 7) return refuse(op, first, kBadRequest);
        out[0] = 7;
        uint32_t count = 1;
        for (uint32_t h = first; h <= last && h <= kAttributeCount && count + 4 <= mtu_; ++h) {
            if (get16(in + 5) != 0x2800 || kTable[h - 1].type != 0x2800 || bytes != 9 ||
                kTable[h - 1].value != get16(in + 7))
                continue;
            put16(out + count, h);
            put16(out + count + 2, group_end(h));
            count += 4;
        }
        return count > 1 ? send(count) : refuse(op, first, kNotFound);
    }
    case 8:
    case 0x10: { // Values of one type; or services with their ends.
        if (bytes != 7 && bytes != 21) return refuse(op, first, kBadRequest);
        const uint16_t type = bytes == 7 ? get16(in + 5) : 0;
        if (op == 0x10 && type != 0x2800) return refuse(op, first, kBadGroup);
        out[0] = static_cast<uint8_t>(op + 1);
        uint32_t count = 2;
        for (uint32_t h = first; h <= last && h <= kAttributeCount; ++h) {
            if (kTable[h - 1].type != type) continue;
            uint8_t v[32];
            uint32_t n = 0;
            const uint8_t why = value(h, v, n);
            const uint32_t head = op == 8 ? 2 : 4;
            if (why && count == 2) return refuse(op, static_cast<uint16_t>(h), why);
            if (why || (count > 2 && out[1] != head + n) || count + head + n > mtu_) break;
            out[1] = static_cast<uint8_t>(head + n);
            put16(out + count, h);
            if (op == 0x10) put16(out + count + 2, group_end(h));
            mem_copy(out + count + head, v, n);
            count += head + n;
        }
        return count > 2 ? send(count) : refuse(op, first, kNotFound);
    }
    case 0x0a:
    case 0x0c: {
        if (bytes < (op == 0x0a ? 3u : 5u)) return refuse(op, first, kBadRequest);
        if (!first || first > kAttributeCount) return refuse(op, first, kBadHandle);
        uint8_t v[32];
        uint32_t n = 0;
        if (const uint8_t why = value(first, v, n)) {
            if (why == kNotPaired) wire_.say("the battery level needs pairing, refused", first);
            return refuse(op, first, why);
        }
        const uint32_t from = op == 0x0a ? 0 : last;
        if (from > n) return refuse(op, first, kBadOffset);
        if (n - from > mtu_ - 1u) n = from + mtu_ - 1u;
        out[0] = static_cast<uint8_t>(op + 1);
        mem_copy(out + 1, v + from, n - from);
        if (first == kBatteryLevel) wire_.say("macOS read the battery level", level_);
        return send(1 + n - from);
    }
    case 0x12:
    case 0x52:
        if (bytes < 3 || !first || first > kAttributeCount)
            return op == 0x12 ? refuse(op, first, kBadHandle) : void();
        if (first != kBatterySwitch || bytes != 5)
            return op == 0x12 ? refuse(op, first, kNotWritable) : void();
        if (!encrypted_) return op == 0x12 ? refuse(op, first, kNotPaired) : void();
        notify_ = in[3] & 1;
        wire_.say("battery notifications", notify_);
        out[0] = 0x13;
        return op == 0x12 ? send(1) : void();
    case 0x1e: // Confirmation of an indication.
    case 0xd2:
        return;
    default:
        if (!(op & 1)) refuse(op, 0, kNotSupported); // Answers are odd.
    }
}

void Sensor::pairing_failed(uint8_t why) noexcept {
    const uint8_t out[2]{5, why};
    pairing_ = 0;
    wire_.say("pairing failed, reason", why);
    wire_.send(wire_.context, kSecurity, out, sizeof(out));
}

/* Vol 3 Part H 2.2.3, c1 with the temporary key 0. Least significant byte first throughout. */
void Sensor::confirm(const uint8_t *random, uint8_t (&out)[16]) const noexcept {
    constexpr uint8_t kZero[16]{};
    uint8_t p1[16], p2[16]{};
    p1[0] = host_type_;
    p1[1] = 1;
    mem_copy(p1 + 2, request_, 7);
    mem_copy(p1 + 9, response_, 7);
    mem_copy(p2, own_, 6);
    mem_copy(p2 + 6, host_, 6);
    for (unsigned i = 0; i < 16; ++i)
        p1[i] ^= random[i];
    aes_little_endian(kZero, p1, p1);
    for (unsigned i = 0; i < 16; ++i)
        p1[i] ^= p2[i];
    aes_little_endian(kZero, p1, out);
}

void Sensor::security(const uint8_t *in, uint32_t bytes) noexcept {
    uint8_t out[17]{};
    switch (in[0]) {
    case 1: // Pairing request.
        if (bytes != 7) return pairing_failed(0x0a);
        mem_copy(request_, in, 7);
        // No input or output, bonding, old pairing: no Secure Connections, so macOS has to take the older way.
        response_[0] = 2;
        response_[1] = 3;
        response_[3] = 1;
        response_[4] = 16;
        response_[5] = 0;
        response_[6] = in[6] & 1;
        wire_.say("pairing request, macOS's abilities", in[1]);
        pairing_ = 1;
        random_fill_(random_, sizeof(random_));
        return wire_.send(wire_.context, kSecurity, response_, 7);
    case 3:
        if (bytes != 17 || pairing_ != 1) return pairing_failed(0x08);
        mem_copy(host_confirm_, in + 1, 16);
        pairing_ = 2;
        out[0] = 3;
        {
            uint8_t ours[16];
            confirm(random_, ours);
            mem_copy(out + 1, ours, 16);
        }
        return wire_.send(wire_.context, kSecurity, out, 17);
    case 4: {
        if (bytes != 17 || pairing_ != 2) return pairing_failed(0x08);
        uint8_t check[16];
        confirm(in + 1, check);
        if (!wifi_native::same_bytes(check, host_confirm_, 16)) return pairing_failed(0x04);
        out[0] = 4;
        mem_copy(out + 1, random_, 16);
        // s1: the lower halves of both random numbers, macOS's lowest.
        uint8_t both[16];
        constexpr uint8_t kZero[16]{};
        mem_copy(both, in + 1, 8);
        mem_copy(both + 8, random_, 8);
        aes_little_endian(kZero, both, short_key_);
        pairing_ = 3;
        return wire_.send(wire_.context, kSecurity, out, 17);
    }
    case 5:
        pairing_ = 0;
        return wire_.say("macOS ended the pairing, reason", bytes > 1 ? in[1] : 0);
    case 6:
    case 7:
    case 8:
    case 9:
    case 10:
        return; // macOS's own keys: not kept.
    default:
        pairing_failed(0x07);
    }
}

bool Sensor::encrypt(const uint8_t *random, uint16_t diversifier, const uint8_t *key) noexcept {
    constexpr uint8_t kZero[8]{};
    if (pairing_ == 3 && !diversifier && wifi_native::same_bytes(random, kZero, 8)) {
        if (!wifi_native::same_bytes(key, short_key_, 16)) return false;
        encrypted_ = true;
        pairing_ = 0;
        keys_due_ = response_[6] & 1;
        wire_.say("sensor paired", 1);
        return true;
    }
    encrypted_ = diversifier == kDiversifier && wifi_native::same_bytes(random, kKeyRandom, 8) &&
                 wifi_native::same_bytes(key, kLongTermKey, 16);
    if (encrypted_) wire_.say("sensor encrypted with the stored key", 1);
    return encrypted_;
}

void Sensor::receive(uint16_t channel, const uint8_t *data, uint32_t bytes) noexcept {
    if (!bytes) return;
    if (channel == kAttributes) return attribute(data, bytes);
    if (channel == kSecurity) return security(data, bytes);
    if (channel == 5 && bytes >= 4 && data[0] != 1) { // Signalling: nothing is supported.
        const uint8_t out[6]{1, data[1], 2, 0, 0, 0};
        wire_.send(wire_.context, 5, out, sizeof(out));
    }
}

void Sensor::tick(uint64_t now) noexcept {
    // Its keys, once macOS knows that the link is encrypted: before that it refuses them.
    if (keys_due_) {
        keys_due_ = false;
        uint8_t out[17]{6};
        mem_copy(out + 1, kLongTermKey, 16);
        wire_.send(wire_.context, kSecurity, out, 17);
        uint8_t which[11]{7};
        put16(which + 1, kDiversifier);
        mem_copy(which + 3, kKeyRandom, 8);
        wire_.send(wire_.context, kSecurity, which, 11);
    }
    if (!notify_ || !encrypted_ || now < next_us_) return;
    if (next_us_) {
        level_ = level_ > 10 ? static_cast<uint8_t>(level_ - 1) : 87;
        const uint8_t out[4]{0x1b, kBatteryLevel, 0, level_};
        wire_.send(wire_.context, kAttributes, out, sizeof(out));
    }
    next_us_ = now + 5000000;
}

} // namespace malum::bt::sim
