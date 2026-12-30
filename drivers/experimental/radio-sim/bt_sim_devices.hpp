// SPDX-License-Identifier: MIT
#pragma once
/* The two devices that the simulated controller hears, from L2CAP upwards: a classic keyboard and a Low Energy battery
 * sensor. They are strict where real ones are, so that a fault of the port or the driver shows. No kernel calls. */
#include <stdint.h>

namespace malum::bt::sim {

/* A device's way out: one L2CAP packet without its header; and a line for the log. */
struct Wire {
    void *context;
    void (*send)(void *context, uint16_t channel, const uint8_t *data, uint32_t bytes);
    void (*say)(const char *what, uint32_t value);
};

/* Real devices make new keys for each pairing. These are fixed, so that a pairing outlives a restart of macOS. */
inline constexpr uint8_t kLinkKey[16]{0x4d, 0x61, 0x6c, 0x75, 0x6d, 0x20, 0x6b, 0x65,
                                      0x79, 0x62, 0x6f, 0x61, 0x72, 0x64, 0x20, 0x31};
inline constexpr uint8_t kLongTermKey[16]{0x4d, 0x61, 0x6c, 0x75, 0x6d, 0x20, 0x73, 0x65,
                                          0x6e, 0x73, 0x6f, 0x72, 0x20, 0x6b, 0x65, 0x79};
inline constexpr uint16_t kDiversifier = 0x4d41;
inline constexpr uint8_t kKeyRandom[8]{1, 2, 3, 4, 5, 6, 7, 8};

/* What the keyboard types, once per connection, three seconds after macOS listens. */
inline constexpr char kTyped[] = "malum";

class Keyboard {
  public:
    void connect(const Wire &wire,
                 bool ours) noexcept; // ours: the keyboard called macOS, and opens the channels.
    void receive(uint16_t channel, const uint8_t *data, uint32_t bytes) noexcept;
    void tick(uint64_t now) noexcept;
    void encrypted(bool on) noexcept { encrypted_ = on; }
    bool listening() const noexcept { return open_[1].ready() && open_[2].ready(); }

  private:
    struct Channel { // One for each service: records, control, interrupt.
        uint16_t theirs, mtu;
        bool used, asked, configured_in, configured_out;
        bool ready() const noexcept { return used && configured_in && configured_out; }
    };
    void signal(const uint8_t *data, uint32_t bytes) noexcept;
    void answer(uint8_t code, uint8_t id, const uint8_t *data, uint32_t bytes) noexcept;
    void configure(uint32_t which) noexcept;
    void records(const uint8_t *data, uint32_t bytes) noexcept;
    void call(uint32_t which) noexcept;

    Wire wire_;
    Channel open_[3];
    bool encrypted_, ours_, called_[3];
    uint8_t next_id_;
    uint32_t typed_;
    uint64_t next_us_;
};

class Sensor {
  public:
    /* Addresses as on the air, least significant byte first; types 0 public, 1 random. `random` fills a buffer. */
    void connect(const Wire &wire, const uint8_t (&host)[6], uint8_t host_type, const uint8_t (&own)[6],
                 void (*random)(uint8_t *, uint32_t)) noexcept;
    void receive(uint16_t channel, const uint8_t *data, uint32_t bytes) noexcept;
    void tick(uint64_t now) noexcept;
    /* macOS starts encryption with this key, least significant byte first. False: the wrong one. */
    bool encrypt(const uint8_t *random, uint16_t diversifier, const uint8_t *key) noexcept;
    bool encrypted() const noexcept { return encrypted_; }
    uint8_t battery() const noexcept { return level_; }

  private:
    void attribute(const uint8_t *data, uint32_t bytes) noexcept;
    void refuse(uint8_t request, uint16_t handle, uint8_t why) noexcept;
    void security(const uint8_t *data, uint32_t bytes) noexcept;
    void pairing_failed(uint8_t why) noexcept;
    void confirm(const uint8_t *random, uint8_t (&out)[16]) const noexcept;

    Wire wire_;
    void (*random_fill_)(uint8_t *, uint32_t);
    uint8_t host_[6], own_[6], host_type_, level_;
    uint16_t mtu_;
    bool encrypted_, notify_, keys_due_;
    uint8_t request_[7], response_[7], host_confirm_[16], random_[16], short_key_[16];
    uint8_t pairing_; // 0 none, 1 answered, 2 confirmed, 3 short key made.
    uint64_t next_us_;
};

/* One AES-128 block, all of it least significant byte first, as HCI and the Security Manager have it. */
void aes_little_endian(const uint8_t *key, const uint8_t *in, uint8_t *out) noexcept;

} // namespace malum::bt::sim
