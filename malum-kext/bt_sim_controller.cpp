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

// Commands that only set something: answered with status 0.
constexpr uint16_t kAccepted[]{
    0x0c01, 0x0c05, 0x0c08, 0x0c16, 0x0c18, 0x0c1c, 0x0c1e, 0x0c20, 0x0c22, 0x0c26, 0x0c2a, 0x0c2c, 0x0c2f,
    0x0c31, 0x0c33, 0x0c39, 0x0c3a, 0x0c3c, 0x0c3f, 0x0c43, 0x0c47, 0x0c49, 0x0c52, 0x0c59, 0x0c5b, 0x0c63,
    0x0c74, 0x0c78, 0x0c80, 0x0c82, 0x080f, 0x0402, 0x0403, 0x0404, 0x2001, 0x2005, 0x2006, 0x2008, 0x2009,
    0x200a, 0x200b, 0x2010, 0x2011, 0x2012, 0x2024, 0x2027, 0x2028, 0x2029, 0x202d, 0x202e, 0x2031, 0x204e,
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

void put16(uint8_t *to, uint32_t value) noexcept {
    to[0] = static_cast<uint8_t>(value);
    to[1] = static_cast<uint8_t>(value >> 8);
}

} // namespace

void Controller::set_up(Clock clock, Random random, Log log, const Faults &faults) noexcept {
    clock_ = clock;
    random_ = random;
    log_ = log;
    faults_ = faults;
}

void Controller::reset() noexcept {
    queued_ = 0;
    le_scan_ = le_active_ = le_filter_ = le_reported_ = inquiry_ = named_ = connecting_ = false;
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
    if (queued_ + 2 + bytes > sizeof(queue_)) return;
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
    if (queued_ > sizeof(queue_) - 300) return false; // No room for the answer.
    if (data[0] == 1 && packet_bytes(data, bytes) == bytes) command(data);
    return true; // Data for a connection that does not exist is dropped.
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
    case 0x0c35: // Host number of completed packets: never answered.
        return;
    case 0x1001:
        out[1] = out[4] = 0x0b; // 5.2
        put16(out + 5, 0x0046); // MediaTek
        put16(out + 7, 0x0001);
        return done(8);
    case 0x1002: // Everything up to 5.0's LE Set Default PHY.
        for (unsigned i = 0; i < 35; ++i)
            out[1 + i] = 0xff;
        out[1 + 35] = 0x60;
        return done(64);
    case 0x1003:
        mem_copy(out + 1, kFeatures, sizeof(kFeatures));
        return done(8);
    case 0x1004:
        out[1] = in[0];
        out[2] = 2;
        if (in[0] == 0) mem_copy(out + 3, kFeatures, sizeof(kFeatures));
        if (in[0] == 1) out[3] = static_cast<uint8_t>(simple_pairing_ | le_host_ << 1 | secure_host_ << 3);
        if (in[0] == 2) out[4] = 3; // Secure connections, ping.
        return count == 1 && in[0] <= 2 ? done(10) : refuse(kInvalid);
    case 0x1005:
        put16(out + 1, 1021);
        out[3] = 64;
        put16(out + 4, 8);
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
    case 0x0405: // Create a connection: nobody answers.
        status(opcode, 0);
        mem_copy(page_target_, in, 6);
        connecting_ = true;
        page_end_us_ = clock_() + 5120000;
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
        put16(out + 1, 251);
        out[3] = 8;
        return done(3);
    case 0x2003:
        mem_copy(out + 1, kLeFeatures, sizeof(kLeFeatures));
        return done(8);
    case 0x200b:
        le_active_ = in[0] == 1;
        return done(0);
    case 0x200c:
        le_scan_ = in[0] != 0;
        le_filter_ = in[1] != 0;
        le_reported_ = false;
        next_advertisement_us_ = clock_() + 100000;
        return done(0);
    case 0x200d: // LE create connection: stays open until it is cancelled.
        status(opcode, 0);
        connecting_ = false;
        return;
    case 0x200e: {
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
        break;
    }
    for (const uint16_t known : kAccepted)
        if (known == opcode) return done(0);
    for (const auto &known : kZeros) {
        if (known.opcode != opcode) continue;
        if (opcode == 0x200f || opcode == 0x202a) out[1] = 16; // Room in the accept and resolving lists.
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
    // Answers written while these are read wait for the next look.
    const uint32_t bytes = queued_;
    uint8_t batch[sizeof(queue_)];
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
