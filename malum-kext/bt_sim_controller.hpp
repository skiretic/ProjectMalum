#pragma once
/* A Bluetooth controller that exists only here, for macOS without a chip: it answers HCI as Vol 4 Part E of the Core
 * specification lists it, and hears two devices. No kernel calls: tests/bt_port_driver.cpp uses it on the host. */
#include "bt_radio.hpp"

namespace malum::bt::sim {

/* A classic keyboard that inquiries find, and a Low Energy sensor that advertises. Least significant byte first. */
inline constexpr uint8_t kOwnAddress[6]{0x01, 0x00, 0xb0, 0x4d, 0x51, 0x00};
inline constexpr uint8_t kClassicAddress[6]{0x02, 0x00, 0xb0, 0x4d, 0x51, 0x00};
inline constexpr uint8_t kLowEnergyAddress[6]{0x03, 0x00, 0xb0, 0x4d, 0x51, 0xc0}; // A static random address.
inline constexpr char kClassicName[] = "Malum Keyboard";
inline constexpr char kLowEnergyName[] = "Malum Sensor";

struct Faults {
    uint64_t dies_after_us; // Once, counted from the first start. 0: never.
    bool never_starts;
    bool stays_dead;       // After dies_after_us.
    void (*start_delay)(); // Or null.
};

class Controller final : public HciRadio {
  public:
    using Clock = uint64_t (*)();
    using Random = void (*)(uint8_t *, uint32_t);
    using Log = void (*)(uint16_t opcode, uint8_t status); // Each opcode once.

    void set_up(Clock clock, Random random, Log log, const Faults &faults) noexcept;

    bool start(const RadioEvents &events) noexcept override;
    void stop() noexcept override;
    bool send(const uint8_t *data, uint32_t bytes) noexcept override;
    bool service() noexcept override;
    bool quiesce() noexcept override {
        running_ = false;
        return true;
    }

    uint32_t starts() const noexcept { return starts_; }
    bool scanning() const noexcept { return le_scan_; }

  private:
    void reset() noexcept;
    void command(const uint8_t *packet) noexcept;
    void queue(const uint8_t *event, uint32_t bytes) noexcept;
    void complete(uint16_t opcode, const uint8_t *values, uint32_t bytes) noexcept;
    void status(uint16_t opcode, uint8_t status) noexcept;
    void finish_inquiry() noexcept;
    void inquiry_result() noexcept;
    void advertisement() noexcept;
    void note(uint16_t opcode, uint8_t status) noexcept;

    Clock clock_;
    Random random_;
    Log log_;
    Faults faults_;
    RadioEvents events_;
    uint64_t first_start_us_, next_advertisement_us_, inquiry_result_us_, inquiry_end_us_, page_end_us_;
    uint32_t starts_, queued_;
    bool running_, died_, le_scan_, le_active_, le_filter_, le_reported_, inquiry_, named_, connecting_;
    uint8_t inquiry_mode_, page_target_[6];
    uint8_t name_[248], class_[3], scan_enable_, simple_pairing_, le_host_, secure_host_;
    uint8_t queue_[4096]; // Length, then the packet, again and again.
    uint16_t seen_[128];
    uint32_t seen_count_;
};

} // namespace malum::bt::sim
