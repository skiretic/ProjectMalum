// SPDX-License-Identifier: MIT
#include "bt_sim_controller.hpp"

#include "bt_packets.hpp"
#include "hot_memory.hpp"
#include "wifi_native_wpa2.hpp"

namespace malum::bt::sim {

namespace {

constexpr uint8_t kUnknownCommand = 0x01, kUnknownConnection = 0x02, kPageTimeout = 0x04, kInvalid = 0x12;

constexpr uint8_t kFeatures[8]{0xbf, 0xfe, 0xcf, 0xfe, 0xdb, 0xff, 0x7b, 0x87};
// Encryption, extended reject, slave feature exchange, ping, longer packets, privacy, extended filters.
constexpr uint8_t kLeFeatures[8]{0xff, 0, 0, 0, 0, 0, 0, 0};
constexpr uint8_t kNewerLeFeatures[8]{0xfd, 0x7d, 0x01, 0xfc, 0, 0, 0, 0};

// Which commands there are, as the MT6635 says it: macOS does not send what is missing here.
constexpr uint8_t kCommands[]{0xbf, 0xff, 0xff, 0x03, 0xcc, 0xff, 0xff, 0xff, 0x3f, 0xff, 0xfc, 0x1f,
                              0xf2, 0x0f, 0xe8, 0xfe, 0x3f, 0xf7, 0x83, 0xff, 0x1c, 0x00, 0x04, 0x07,
                              0x61, 0xf7, 0xff, 0xff, 0x7f, 0x38, 0x00, 0x00, 0xfe, 0xc0, 0xff, 0xff,
                              0xff, 0xff, 0xff, 0x07, 0x20, 0xfc, 0xff, 0xff, 0x07, 0x3c};
// Commands that only set something: answered with status 0.
constexpr uint16_t kAccepted[]{
    0x0c01, 0x0c05, 0x0c08, 0x0c16, 0x0c18, 0x0c1c, 0x0c1e, 0x0c20, 0x0c22, 0x0c26, 0x0c2a, 0x0c2f,
    0x0c31, 0x0c33, 0x0c39, 0x0c3a, 0x0c3c, 0x0c3f, 0x0c43, 0x0c47, 0x0c49, 0x0c52, 0x0c59, 0x0c63,
    0x0c74, 0x0c78, 0x0c80, 0x0c82, 0x080f, 0x0402, 0x0403, 0x0404, 0x2001, 0x2006, 0x2008, 0x2009,
    0x200a, 0x200b, 0x2024, 0x2027, 0x2028, 0x2029, 0x202d, 0x202e, 0x2031, 0x204e,
};

// Commands that read a setting which this controller does not keep: the bytes after the status, all zero.
struct Zeros {
    uint16_t opcode;
    uint8_t bytes;
};
constexpr Zeros kZeros[]{
    {0x0c12, 2},  {0x0c15, 2}, {0x0c17, 2}, {0x0c1b, 4}, {0x0c1d, 4}, {0x0c1f, 1}, {0x0c21, 1},
    {0x0c25, 2},  {0x0c2e, 1}, {0x0c38, 1}, {0x0c42, 1}, {0x0c46, 1}, {0x0c48, 1}, {0x0c51, 241},
    {0x0c57, 32}, {0x0c58, 1}, {0x0c5a, 1}, {0x0c62, 1}, {0x0c64, 1}, {0x0c73, 4}, {0x0c79, 1},
    {0x0c7b, 2},  {0x080e, 2}, {0x100b, 2}, {0x2007, 1}, {0x200f, 1}, {0x202a, 1}, {0x204b, 2},
};

// For faults_.newer: extended advertising and scanning, which are accepted and find nothing.
constexpr Zeros kNewer[]{
    {0x2035, 0}, {0x2036, 1}, {0x2037, 0}, {0x2038, 0}, {0x2039, 0}, {0x203a, 2}, {0x203b, 1},
    {0x203c, 0}, {0x203d, 0}, {0x203e, 0}, {0x203f, 0}, {0x2040, 0}, {0x2041, 0}, {0x2042, 0},
    {0x2047, 0}, {0x2048, 0}, {0x2049, 0}, {0x204a, 1}, {0x2059, 0}, {0x2074, 0},
};

void put16(uint8_t *to, uint32_t value) noexcept {
    to[0] = static_cast<uint8_t>(value);
    to[1] = static_cast<uint8_t>(value >> 8);
}

} // namespace

void Controller::set_up(Clock clock, Random random, Log log, Say say, const Faults &faults) noexcept {
    clock_ = clock;
    random_ = random;
    log_ = log;
    say_ = say;
    faults_ = faults;
}

void Controller::reset() noexcept {
    queued_ = 0;
    le_scan_ = le_active_ = le_filter_ = le_reported_ = inquiry_ = named_ = connecting_ = false;
    for (auto &l : link_)
        l.up = l.encrypted = false, l.waiting = l.wanted = 0;
    le_connecting_ = le_any_ = call_waits_ = false;
    call_us_ = 0;
    calls_ = 0;
    inquiry_mode_ = scan_enable_ = simple_pairing_ = le_host_ = secure_host_ = 0;
    mem_zero(name_, sizeof(name_));
    mem_zero(class_, sizeof(class_));
}

bool Controller::start(const RadioEvents &events) noexcept {
    if (faults_.start_delay && !starts_) faults_.start_delay();
    if (faults_.never_starts || (faults_.stays_dead && died_)) return false;
    events_ = events;
    if (!starts_++) first_start_us_ = clock_();
    reset();
    return running_ = true;
}

void Controller::stop() noexcept {
    running_ = false;
}

void Controller::queue(const uint8_t *event, uint32_t bytes) noexcept {
    if (queued_ + 2 + bytes > sizeof(queue_)) return say_("the simulation has no room for a packet", bytes);
    put16(queue_ + queued_, bytes);
    mem_copy(queue_ + queued_ + 2, event, bytes);
    queued_ += 2 + bytes;
}

void Controller::note(uint16_t opcode, uint8_t status) noexcept {
    for (uint32_t i = 0; i < seen_count_; ++i)
        if (seen_[i] == opcode) return;
    if (seen_count_ == sizeof(seen_) / sizeof(seen_[0])) return;
    seen_[seen_count_++] = opcode;
    log_(opcode, status);
}

// `values` begins with the status.
void Controller::complete(uint16_t opcode, const uint8_t *values, uint32_t bytes) noexcept {
    uint8_t event[7 + 255]{4, 0x0e, static_cast<uint8_t>(3 + bytes), 1};
    put16(event + 4, opcode);
    mem_copy(event + 6, values, bytes);
    queue(event, 6 + bytes);
    note(opcode, values[0]);
}

void Controller::status(uint16_t opcode, uint8_t value) noexcept {
    uint8_t event[7]{4, 0x0f, 4, value, 1};
    put16(event + 5, opcode);
    queue(event, sizeof(event));
    note(opcode, value);
}

bool Controller::send(const uint8_t *data, uint32_t bytes) noexcept {
    if (!running_) return false;
    if (queued_ > sizeof(queue_) - 1500) return false; // No room for the answer.
    if (data[0] == 1 && packet_bytes(data, bytes) == bytes) command(data);
    if (data[0] == 2 && packet_bytes(data, bytes) == bytes) this->data(data + 1, bytes - 1);
    return true;
}

void Controller::command(const uint8_t *packet) noexcept {
    const uint16_t opcode = command_opcode(packet);
    const uint8_t *in = packet + 4;
    const uint8_t count = packet[3];
    uint8_t out[1 + 248]{};
    const auto done = [&](uint32_t bytes) { complete(opcode, out, 1 + bytes); };
    const auto refuse = [&](uint8_t why) {
        out[0] = why;
        done(0);
    };
    switch (opcode) {
    case 0x0c03:
        reset();
        return done(0);
    case 0x0c2c: // Both are unknown to the MT6635, which says so in this form.
    case 0x0c5b:
        return status(opcode, kUnknownCommand);
    case 0x0c35: // Host number of completed packets: never answered.
        return;
    case 0x1001:
        out[1] = out[4] = faults_.newer ? 0x0d : 0x0b; // 5.4 or 5.2
        put16(out + 5, 0x0046);                        // MediaTek
        put16(out + 7, 0x0001);
        return done(8);
    case 0x1002:
        mem_copy(out + 1, kCommands, sizeof(kCommands));
        return done(64);
    case 0x1003:
        mem_copy(out + 1, kFeatures, sizeof(kFeatures));
        return done(8);
    case 0x1004:
        out[1] = in[0];
        out[2] = 2;
        if (in[0] == 0) mem_copy(out + 3, kFeatures, sizeof(kFeatures));
        if (in[0] == 1) out[3] = static_cast<uint8_t>(simple_pairing_ | le_host_ << 1 | secure_host_ << 3);
        if (in[0] == 2) out[3] = faults_.newer ? 5 : 0, out[4] = 3; // Secure connections, ping.
        return count == 1 && in[0] <= 2 ? done(10) : refuse(kInvalid);
    case 0x1005:
        put16(out + 1, kClassicBytes);
        out[3] = 64;
        put16(out + 4, kClassicBuffers);
        put16(out + 6, 8);
        return done(7);
    case 0x1009:
        mem_copy(out + 1, kOwnAddress, 6);
        return done(6);
    case 0x0c0d: // Stored link keys: room for none.
        return done(4);
    case 0x0c13:
        if (count == sizeof(name_)) mem_copy(name_, in, sizeof(name_));
        return done(0);
    case 0x0c14:
        mem_copy(out + 1, name_, sizeof(name_));
        return done(sizeof(name_));
    case 0x0c19:
        out[1] = scan_enable_;
        return done(1);
    case 0x0c1a:
        scan_enable_ = in[0];
        // The keyboard calls when macOS can be called, three times. An unknown keyboard is turned away.
        if (in[0] & 2 && !link_[0].up && !call_us_ && calls_ < 3) call_us_ = clock_() + 6000000;
        return done(0);
    case 0x0c23:
        mem_copy(out + 1, class_, 3);
        return done(3);
    case 0x0c24:
        mem_copy(class_, in, 3);
        return done(0);
    case 0x0c44:
        out[1] = inquiry_mode_;
        return done(1);
    case 0x0c45:
        inquiry_mode_ = in[0];
        return done(0);
    case 0x0c55:
        out[1] = simple_pairing_;
        return done(1);
    case 0x0c56:
        simple_pairing_ = in[0] & 1;
        return done(0);
    case 0x0c6c:
        out[1] = le_host_;
        return done(2);
    case 0x0c6d:
        le_host_ = in[0] & 1;
        return done(0);
    case 0x0c7a:
        secure_host_ = in[0] & 1;
        return done(0);
    case 0x0401: // Inquiry: access code (3), length in 1.28 s, how many answers.
        if (count != 5 || !in[3] || in[3] > 0x30) return status(opcode, kInvalid);
        status(opcode, 0);
        inquiry_ = true;
        named_ = false;
        inquiry_result_us_ = clock_() + 700000;
        inquiry_end_us_ = clock_() + in[3] * 1280000ull;
        return;
    case 0x0402:
        inquiry_ = false;
        return done(0);
    case 0x0405: // Create a connection: only the keyboard answers.
        if (link_[0].up && wifi_native::same_bytes(in, kClassicAddress, 6)) return status(opcode, 0x0b);
        status(opcode, 0);
        mem_copy(page_target_, in, 6);
        connecting_ = true;
        page_end_us_ = clock_() + (wifi_native::same_bytes(in, kClassicAddress, 6) ? 400000 : 5120000);
        return;
    case 0x0408:
        mem_copy(out + 1, in, 6);
        return done(6);
    case 0x0419: { // Remote name.
        status(opcode, 0);
        uint8_t event[3 + 255]{4, 7, 255};
        event[3] = wifi_native::same_bytes(in, kClassicAddress, 6) ? 0 : kPageTimeout;
        mem_copy(event + 4, in, 6);
        if (!event[3]) mem_copy(event + 10, kClassicName, sizeof(kClassicName));
        return queue(event, sizeof(event));
    }
    case 0x041a:
        mem_copy(out + 1, in, 6);
        return done(6);
    case 0x2002:
        put16(out + 1, kLowEnergyBytes);
        out[3] = kLowEnergyBuffers;
        return done(3);
    case 0x2003:
        mem_copy(out + 1, faults_.newer ? kNewerLeFeatures : kLeFeatures, sizeof(kLeFeatures));
        return done(8);
    case 0x2060: // As 0x2002, and no buffers for isochronous data.
        if (!faults_.newer) break;
        put16(out + 1, kLowEnergyBytes);
        out[3] = kLowEnergyBuffers;
        return done(6);
    case 0x200b:
        le_active_ = in[0] == 1;
        return done(0);
    case 0x200c:
        le_scan_ = in[0] != 0;
        le_filter_ = in[1] != 0;
        le_reported_ = false;
        next_advertisement_us_ = clock_() + 100000;
        return done(0);
    case 0x2005:
        mem_copy(random_address_, in, 6);
        return done(0);
    case 0x2011: // The accept list has room for one here, which is the sensor.
        if (wifi_native::same_bytes(in + 1, kLowEnergyAddress, 6)) mem_copy(accept_, in + 1, 6);
        return done(0);
    case 0x2010:
    case 0x2012:
        mem_zero(accept_, sizeof(accept_));
        return done(0);
    case 0x200d: // LE create connection: stays open until the device is there or it is cancelled.
        if (count != 25 || le_connecting_ || link_[1].up) return status(opcode, 0x0c);
        status(opcode, 0);
        le_connecting_ = true;
        le_any_ = in[4] == 1;
        mem_copy(le_target_, in + 6, 6);
        own_type_ = in[12];
        connect_us_ = clock_() + 300000;
        return;
    case 0x200e: {
        if (!le_connecting_) return refuse(0x0c);
        le_connecting_ = false;
        done(0);
        uint8_t event[4 + 18]{4, 0x3e, 19, 1, kUnknownConnection};
        return queue(event, sizeof(event));
    }
    case 0x2017: { // AES-128 of one block, all of it least significant byte first.
        uint8_t key[16], block[16];
        for (unsigned i = 0; i < 16; ++i) {
            key[i] = in[15 - i];
            block[i] = in[31 - i];
        }
        wifi_native::native::aes128_encrypt_block(key, block, block);
        for (unsigned i = 0; i < 16; ++i)
            out[1 + i] = block[15 - i];
        return done(16);
    }
    case 0x2018:
        random_(out + 1, 8);
        return done(8);
    case 0x201c:
        for (unsigned i = 0; i < 5; ++i)
            out[1 + i] = 0xff;
        out[6] = 0x03;
        return done(8);
    case 0x2023:
        put16(out + 1, 27);
        put16(out + 3, 328);
        return done(4);
    case 0x202f:
        put16(out + 1, 251);
        put16(out + 3, 2120);
        put16(out + 5, 251);
        put16(out + 7, 2120);
        return done(8);
    default:
        if (link_command(opcode, in, count)) return;
        break;
    }
    for (const uint16_t known : kAccepted)
        if (known == opcode) return done(0);
    for (const auto &known : kZeros) {
        if (known.opcode != opcode) continue;
        if (opcode == 0x200f || opcode == 0x202a) out[1] = 16; // Room in the accept and resolving lists.
        return done(known.bytes);
    }
    if (faults_.newer)
        for (const auto &known : kNewer) {
            if (known.opcode != opcode) continue;
            if (opcode == 0x203a) put16(out + 1, 251);
            if (opcode == 0x203b) out[1] = 4;
            return done(known.bytes);
        }
    refuse(kUnknownCommand);
}

void Controller::inquiry_result() noexcept {
    constexpr uint32_t name = sizeof(kClassicName) - 1;
    uint8_t event[3 + 255]{4, 0x2f, 255, 1};
    mem_copy(event + 4, kClassicAddress, 6);
    event[10] = 1;    // Page scan repetition.
    event[12] = 0x40; // Class 0x002540, a keyboard.
    event[13] = 0x25;
    event[17] = static_cast<uint8_t>(-50);
    event[18] = static_cast<uint8_t>(name + 1);
    event[19] = 9; // Complete name.
    mem_copy(event + 20, kClassicName, name);
    if (inquiry_mode_ == 2) return queue(event, sizeof(event));
    // Older forms: without the name, and mode 0 also without the strength.
    event[1] = inquiry_mode_ ? 0x22 : 0x02;
    event[2] = 15;
    if (!inquiry_mode_) {
        event[12] = 0, event[13] = 0x40, event[14] = 0x25, event[15] = 0, event[16] = 0, event[17] = 0;
    }
    queue(event, 18);
}

void Controller::finish_inquiry() noexcept {
    inquiry_ = false;
    constexpr uint8_t event[]{4, 1, 1, 0};
    queue(event, sizeof(event));
}

void Controller::advertisement() noexcept {
    constexpr uint32_t name = sizeof(kLowEnergyName) - 1;
    uint8_t event[64]{4, 0x3e, 0, 2, 1, 0, 1};
    mem_copy(event + 7, kLowEnergyAddress, 6);
    uint8_t *data = event + 14;
    // Flags, battery service, name.
    constexpr uint8_t head[]{2, 1, 6, 3, 3, 0x0f, 0x18};
    mem_copy(data, head, sizeof(head));
    data[sizeof(head)] = static_cast<uint8_t>(name + 1);
    data[sizeof(head) + 1] = 9;
    mem_copy(data + sizeof(head) + 2, kLowEnergyName, name);
    const uint32_t bytes = sizeof(head) + 2 + name;
    event[13] = static_cast<uint8_t>(bytes);
    data[bytes] = static_cast<uint8_t>(-55);
    event[2] = static_cast<uint8_t>(11 + bytes + 1);
    queue(event, 3u + event[2]);
    if (!le_active_) return;
    event[5] = 4; // The scan response, empty.
    event[13] = 0;
    event[14] = static_cast<uint8_t>(-55);
    event[2] = 12;
    queue(event, 15);
}

// ---- Links

void Controller::event(uint8_t code, const uint8_t *values, uint32_t bytes) noexcept {
    uint8_t out[3 + 255]{4, code, static_cast<uint8_t>(bytes)};
    mem_copy(out + 3, values, bytes);
    queue(out, 3 + bytes);
}
void Controller::low_energy_event(uint8_t code, const uint8_t *values, uint32_t bytes) noexcept {
    uint8_t out[64]{code};
    mem_copy(out + 1, values, bytes);
    event(0x3e, out, 1 + bytes);
}

void Controller::link_up(bool low_energy, bool ours) noexcept {
    auto &l = link_[low_energy];
    l.up = true;
    l.encrypted = false;
    l.waiting = l.wanted = 0;
    const Wire wire{
        this,
        low_energy
            ? +[](void *context, uint16_t channel, const uint8_t *data,
                  uint32_t bytes) { static_cast<Controller *>(context)->deliver(1, channel, data, bytes); }
            : +[](void *context, uint16_t channel, const uint8_t *data,
                  uint32_t bytes) { static_cast<Controller *>(context)->deliver(0, channel, data, bytes); },
        say_};
    if (!low_energy) {
        secured_ = false;
        question_ = 0;
        keyboard_.connect(wire, ours);
        uint8_t v[11]{};
        put16(v + 1, kClassicHandle);
        mem_copy(v + 3, kClassicAddress, 6);
        v[9] = 1;
        event(3, v, sizeof(v));
        say_("keyboard connected, by itself", ours);
        return;
    }
    uint8_t host[6];
    mem_copy(host, own_type_ & 1 ? random_address_ : kOwnAddress, 6);
    sensor_.connect(wire, host, own_type_ & 1, kLowEnergyAddress, random_);
    le_scan_ = false;
    uint8_t v[18]{};
    put16(v + 1, kLowEnergyHandle);
    v[4] = 1; // Its address is random.
    mem_copy(v + 5, kLowEnergyAddress, 6);
    put16(v + 11, 24);
    put16(v + 15, 500);
    low_energy_event(1, v, sizeof(v));
    say_("sensor connected, macOS's address type", own_type_);
}

void Controller::link_down(uint32_t which, uint8_t reason) noexcept {
    auto &l = link_[which];
    l.up = l.encrypted = false;
    uint8_t v[4]{};
    put16(v + 1, which ? kLowEnergyHandle : kClassicHandle);
    v[3] = reason;
    event(5, v, sizeof(v));
    say_(which ? "sensor disconnected, reason" : "keyboard disconnected, reason", reason);
}

void Controller::encryption(uint32_t which, uint8_t value, bool on) noexcept {
    link_[which].encrypted = on && !value;
    if (!which) keyboard_.encrypted(link_[0].encrypted);
    uint8_t v[4]{value};
    put16(v + 1, which ? kLowEnergyHandle : kClassicHandle);
    v[3] = on && !value;
    event(8, v, sizeof(v));
}

/* One L2CAP packet from a device, in as many pieces as the link needs. */
void Controller::deliver(uint32_t which, uint16_t channel, const uint8_t *packet, uint32_t bytes) noexcept {
    const uint32_t most = which ? kLowEnergyBytes : kClassicBytes, whole = bytes + 4;
    for (uint32_t done = 0; done < whole;) {
        uint8_t out[5 + kClassicBytes]{2};
        const uint32_t count = whole - done < most ? whole - done : most;
        put16(out + 1, (which ? kLowEnergyHandle : kClassicHandle) | (done ? 0x1000u : 0x2000u));
        put16(out + 3, count);
        for (uint32_t i = 0; i < count; ++i) {
            const uint32_t at = done + i;
            out[5 + i] = static_cast<uint8_t>(at >= 4   ? packet[at - 4]
                                              : at == 0 ? bytes
                                              : at == 1 ? bytes >> 8
                                              : at == 2 ? channel
                                                        : channel >> 8);
        }
        queue(out, 5 + count);
        done += count;
    }
}

/* From macOS: handle and flags, length, a piece of an L2CAP packet. */
void Controller::data(const uint8_t *in, uint32_t bytes) noexcept {
    const uint16_t head = static_cast<uint16_t>(in[0] | in[1] << 8), handle = head & 0x0fff;
    const uint32_t which = handle == kLowEnergyHandle;
    auto &l = link_[which];
    if ((!which && handle != kClassicHandle) || !l.up) return say_("data for a link that is down", handle);
    if (++l.waiting > (which ? kLowEnergyBuffers : kClassicBuffers)) {
        ++overruns_;
        say_("macOS sent more packets than there are buffers", l.waiting);
    }
    in += 4;
    bytes -= 4;
    if (bytes > (which ? kLowEnergyBytes : kClassicBytes))
        return say_("a packet longer than the buffers", bytes);
    if ((head >> 12 & 3) != 1) {
        if (l.wanted) say_("an unfinished packet was dropped", l.got);
        l.got = 0;
        l.wanted = bytes >= 4 ? 4u + (in[0] | in[1] << 8) : 0;
    } else if (!l.wanted) {
        return say_("a piece without a beginning", bytes);
    }
    if (l.wanted > sizeof(l.packet) || l.got + bytes > l.wanted) {
        say_("a packet with a wrong length", l.wanted);
        l.wanted = 0;
        return;
    }
    mem_copy(l.packet + l.got, in, bytes);
    l.got += bytes;
    if (l.got != l.wanted || !l.wanted) return;
    l.wanted = 0;
    const uint16_t channel = static_cast<uint16_t>(l.packet[2] | l.packet[3] << 8);
    if (which)
        sensor_.receive(channel, l.packet + 4, l.got - 4);
    else
        keyboard_.receive(channel, l.packet + 4, l.got - 4);
}

/* The commands for links, pairing and encryption. False: not one of them. */
bool Controller::link_command(uint16_t opcode, const uint8_t *in, uint8_t count) noexcept {
    const uint16_t handle = count >= 2 ? static_cast<uint16_t>((in[0] | in[1] << 8) & 0x0fff) : 0xffff;
    const uint32_t which = handle == kLowEnergyHandle;
    const bool known = (handle == kClassicHandle || which) && link_[which].up;
    uint8_t v[1 + 64]{};
    // Events that start with status and handle; answers with the handle or the keyboard's address.
    const auto with_handle = [&](uint8_t code, uint32_t bytes) {
        put16(v + 1, handle);
        status(opcode, 0);
        event(code, v, bytes);
    };
    const auto done_handle = [&](uint32_t bytes) {
        v[0] = known ? 0 : kUnknownConnection;
        put16(v + 1, handle);
        complete(opcode, v, bytes);
    };
    // An answer to a question of the controller. A second one, or one that nobody asked for, is refused.
    const auto done_address = [&](uint8_t question) {
        v[0] = !link_[0].up || !wifi_native::same_bytes(in, kClassicAddress, 6) ? kUnknownConnection
               : question_ != question                                          ? 0x0c
                                                                                : 0;
        if (!v[0]) question_ = 0;
        if (v[0] == 0x0c) say_("an answer that nobody asked for, command", opcode);
        mem_copy(v + 1, in, 6);
        complete(opcode, v, 7);
        return !v[0];
    };
    const auto keyboard_event = [&](uint8_t code, uint32_t bytes) { // Starts with the keyboard's address.
        if (code == 0x16 || code == 0x17 || code == 0x31 || code == 0x33) question_ = code;
        mem_copy(v, kClassicAddress, 6);
        event(code, v, bytes);
    };
    const auto authenticated = [&](uint8_t value) {
        secured_ = !value;
        uint8_t e[3]{value};
        put16(e + 1, kClassicHandle);
        event(6, e, sizeof(e));
        say_(value ? "keyboard not authenticated, status" : "keyboard authenticated", value);
    };
    switch (opcode) {
    case 0x0409: // Accept the keyboard's call; or not.
    case 0x040a:
        if (!call_waits_) return status(opcode, kUnknownConnection), true;
        call_waits_ = false;
        status(opcode, 0);
        if (opcode == 0x0409) {
            link_up(false, true);
        } else {
            v[0] = in[6];
            mem_copy(v + 3, kClassicAddress, 6);
            v[9] = 1;
            event(3, v, 11);
            say_("macOS turned the keyboard away, reason", in[6]);
        }
        return true;
    case 0x0406:
    case 0x040f:
    case 0x0411:
    case 0x0413:
    case 0x041b:
    case 0x041c:
    case 0x041d:
    case 0x041f:
    case 0x0803:
    case 0x0804:
    case 0x2013:
    case 0x2016:
    case 0x2019:
    case 0x2032:
        if (!known) return status(opcode, kUnknownConnection), true;
        break;
    default:
        break;
    }
    switch (opcode) {
    case 0x0406:
        status(opcode, 0);
        link_down(which, 0x16);
        return true;
    case 0x040f:
        put16(v + 3, 0xcc18);
        with_handle(0x1d, 5);
        return true;
    case 0x0411: // First the question for a stored key.
        status(opcode, 0);
        keyboard_event(0x17, 6);
        return true;
    case 0x040b:
        if (!done_address(0x17)) return true;
        authenticated(wifi_native::same_bytes(in + 6, kLinkKey, 16) ? 0 : 0x05);
        return true;
    case 0x040c: // None: pair.
        if (!done_address(0x17)) return true;
        if (!simple_pairing_) {
            say_("macOS wants a PIN instead of simple pairing", 0);
            keyboard_event(0x16, 6);
            return true;
        }
        keyboard_event(0x31, 6);
        return true;
    case 0x040d: // PIN pairing is not supported by the keyboard.
    case 0x040e:
        if (done_address(0x16)) authenticated(0x05);
        return true;
    case 0x042b:
        if (!done_address(0x31)) return true;
        say_("keyboard pairing, macOS's abilities", in[6]);
        v[6] = 3; // Neither display nor keys for a code: pairs without one.
        v[7] = 0;
        v[8] = 4;
        keyboard_event(0x32, 9);
        mem_zero(v, sizeof(v));
        put16(v + 6, 123456 & 0xffff);
        put16(v + 8, 123456 >> 16);
        keyboard_event(0x33, 10);
        return true;
    case 0x0434:
    case 0x042d:
        if (!done_address(opcode == 0x0434 ? 0x31 : 0x33)) return true;
        mem_zero(v, sizeof(v));
        v[0] = 0x05;
        mem_copy(v + 1, kClassicAddress, 6);
        event(0x36, v, 7);
        authenticated(0x05);
        return true;
    case 0x042c: {
        if (!done_address(0x33)) return true;
        mem_zero(v, sizeof(v));
        mem_copy(v + 1, kClassicAddress, 6);
        event(0x36, v, 7);
        mem_copy(v + 6, kLinkKey, 16);
        v[22] = 4; // Not checked by a person.
        keyboard_event(0x18, 23);
        authenticated(0);
        return true;
    }
    case 0x0413:
        status(opcode, 0);
        encryption(0, in[2] && !secured_ ? 0x06 : 0, in[2]);
        return true;
    case 0x041b:
        mem_copy(v + 3, kFeatures, 8);
        with_handle(0x0b, 11);
        return true;
    case 0x041c:
        v[3] = in[2];
        v[4] = 1;
        if (in[2] == 0) mem_copy(v + 5, kFeatures, 8);
        if (in[2] == 1) v[5] = 1; // The keyboard has simple pairing on, and no Secure Connections.
        with_handle(0x23, 13);
        return true;
    case 0x041d:
        v[3] = 0x09; // 5.0
        put16(v + 4, 0xffff);
        with_handle(0x0c, 8);
        return true;
    case 0x041f:
        with_handle(0x1c, 5);
        return true;
    case 0x0803:
    case 0x0804:
        v[3] = opcode == 0x0803 ? 2 : 0;
        put16(v + 4, opcode == 0x0803 ? in[2] | in[3] << 8 : 0);
        with_handle(0x14, 6);
        return true;
    case 0x0809: // We are the master.
        done_handle(4);
        return true;
    case 0x080b:
        status(opcode, 0);
        v[0] = 0;
        mem_copy(v + 1, in, 6);
        event(0x12, v, 8);
        return true;
    case 0x080c:
        done_handle(5);
        return true;
    case 0x080d:
    case 0x0811:
    case 0x0c28:
    case 0x0c37:
    case 0x2022:
        done_handle(3);
        return true;
    case 0x0c27:
    case 0x0c36:
        put16(v + 3, opcode == 0x0c36 ? 0x7d00 : 0);
        done_handle(5);
        return true;
    case 0x0c2d:
    case 0x1403:
    case 0x1405:
        v[3] = opcode == 0x1403 ? 0xff : opcode == 0x1405 && which ? static_cast<uint8_t>(-55) : 0;
        done_handle(4);
        return true;
    case 0x1408:
        v[3] = 16;
        done_handle(4);
        return true;
    case 0x2013:
        status(opcode, 0);
        put16(v + 1, handle);
        mem_copy(v + 3, in + 4, 6); // The longest interval that was asked for, latency, timeout.
        low_energy_event(3, v, 9);
        return true;
    case 0x2015:
        for (unsigned i = 0; i < 5; ++i)
            v[3 + i] = i < 4 ? 0xff : 0x1f;
        done_handle(8);
        return true;
    case 0x2016:
        status(opcode, 0);
        put16(v + 1, handle);
        v[3] = 0x01; // Encryption only.
        low_energy_event(4, v, 11);
        return true;
    case 0x2019: { // Random number, diversifier, key.
        if (count != 28) return status(opcode, kInvalid), true;
        status(opcode, 0);
        if (sensor_.encrypt(in + 2, static_cast<uint16_t>(in[10] | in[11] << 8), in + 12))
            encryption(1, 0, true);
        else
            encryption(1, 0x06, false);
        return true;
    }
    case 0x2030:
        v[3] = v[4] = 1;
        done_handle(5);
        return true;
    case 0x2032:
        status(opcode, 0);
        put16(v + 1, handle);
        v[3] = v[4] = 1;
        low_energy_event(0x0c, v, 5);
        return true;
    default:
        return false;
    }
}

/* What the links do by themselves: calls, typing, notifications, and the reports of finished packets. */
void Controller::links(uint64_t now) noexcept {
    if (le_connecting_ && now >= connect_us_ &&
        wifi_native::same_bytes(le_any_ ? accept_ : le_target_, kLowEnergyAddress, 6)) {
        le_connecting_ = false;
        link_up(true, false);
    }
    if (call_us_ && now >= call_us_) {
        call_us_ = ++calls_ < 3 && !link_[0].up ? now + 20000000 : 0;
        if (scan_enable_ & 2 && !link_[0].up && !connecting_ && !call_waits_) {
            uint8_t v[10];
            mem_copy(v, kClassicAddress, 6);
            v[6] = 0x40, v[7] = 0x25, v[8] = 0, v[9] = 1;
            event(4, v, sizeof(v));
            call_waits_ = true;
        }
    }
    if (link_[0].up) keyboard_.tick(now);
    if (link_[1].up) sensor_.tick(now);
    for (uint32_t which = 0; which < 2; ++which) {
        if (!link_[which].waiting || !link_[which].up) continue;
        uint8_t v[5]{1};
        put16(v + 1, which ? kLowEnergyHandle : kClassicHandle);
        put16(v + 3, link_[which].waiting);
        event(0x13, v, sizeof(v));
        link_[which].waiting = 0;
    }
}

bool Controller::service() noexcept {
    if (!running_) return false;
    const uint64_t now = clock_();
    if (faults_.dies_after_us && !died_ && now - first_start_us_ >= faults_.dies_after_us) {
        died_ = true;
        running_ = false;
        return false;
    }
    if (inquiry_ && !named_ && now >= inquiry_result_us_) {
        named_ = true;
        inquiry_result();
    }
    if (inquiry_ && now >= inquiry_end_us_) finish_inquiry();
    if (connecting_ && now >= page_end_us_) {
        connecting_ = false;
        if (wifi_native::same_bytes(page_target_, kClassicAddress, 6)) return link_up(false, false), true;
        uint8_t event[14]{4, 3, 11, kPageTimeout};
        mem_copy(event + 6, page_target_, 6);
        event[12] = 1;
        queue(event, sizeof(event));
    }
    if (le_scan_ && now >= next_advertisement_us_ && !(le_filter_ && le_reported_)) {
        le_reported_ = true;
        next_advertisement_us_ = now + 500000;
        advertisement();
    }
    links(now);
    // Answers written while these are read wait for the next look.
    const uint32_t bytes = queued_;
    uint8_t *batch = queue2_; // Too large for a kernel stack.
    mem_copy(batch, queue_, bytes);
    queued_ = 0;
    for (uint32_t at = 0; at < bytes;) {
        const uint32_t count = batch[at] | batch[at + 1] << 8;
        events_.packet(events_.context, batch + at + 2, count);
        at += 2 + count;
    }
    return true;
}

} // namespace malum::bt::sim
