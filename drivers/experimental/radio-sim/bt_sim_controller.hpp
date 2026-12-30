// SPDX-License-Identifier: MIT
#pragma once
/* A Bluetooth controller that exists only here, for macOS without a chip: it answers HCI as Vol 4 Part E of the Core
 * specification lists it, hears two devices, and connects and pairs them. No kernel calls: tests/bt_port_driver.cpp uses it on the host. */
#include "bt_radio.hpp"
#include "bt_sim_devices.hpp"

namespace malum::bt::sim {

/* A classic keyboard that inquiries find, and a Low Energy sensor that advertises. Least significant byte first. */
inline constexpr uint8_t kOwnAddress[6]{0x01, 0x00, 0xb0, 0x4d, 0x51, 0x00};
inline constexpr uint8_t kClassicAddress[6]{0x02, 0x00, 0xb0, 0x4d, 0x51, 0x00};
inline constexpr uint8_t kLowEnergyAddress[6]{0x03, 0x00, 0xb0, 0x4d, 0x51, 0xc0}; // A static random address.
inline constexpr char kClassicName[] = "Malum Keyboard";
inline constexpr char kLowEnergyName[] = "Malum Sensor";

inline constexpr uint16_t kClassicHandle = 0x0001, kLowEnergyHandle = 0x0040;
/* What macOS may have under way at once, as Read Buffer Size tells it: classic and Low Energy. */
inline constexpr uint32_t kClassicBuffers = 8, kLowEnergyBuffers = 8, kClassicBytes = 1021,
                          kLowEnergyBytes = 251;

struct Faults {
    uint64_t dies_after_us; // Once, counted from the first start. 0: never.
    bool never_starts;
    bool stays_dead;       // After dies_after_us.
    void (*start_delay)(); // Or null.
    bool newer; // The version and Low Energy features of the MT6635: macOS then starts with newer commands.
};

class Controller final : public HciRadio {
  public:
    using Clock = uint64_t (*)();
    using Random = void (*)(uint8_t *, uint32_t);
    using Log = void (*)(uint16_t opcode, uint8_t status); // Each opcode once.
    using Say = void (*)(const char *what, uint32_t value);

    void set_up(Clock clock, Random random, Log log, Say say, const Faults &faults) noexcept;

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
    const Keyboard &keyboard() const noexcept { return keyboard_; }
    const Sensor &sensor() const noexcept { return sensor_; }
    uint32_t overruns() const noexcept { return overruns_; }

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
    bool link_command(uint16_t opcode, const uint8_t *in, uint8_t count) noexcept;
    void event(uint8_t code, const uint8_t *values, uint32_t bytes) noexcept;
    void low_energy_event(uint8_t code, const uint8_t *values, uint32_t bytes) noexcept;
    void data(const uint8_t *packet, uint32_t bytes) noexcept;
    void deliver(uint32_t which, uint16_t channel, const uint8_t *packet, uint32_t bytes) noexcept;
    void link_up(bool low_energy, bool ours) noexcept;
    void link_down(uint32_t which, uint8_t reason) noexcept;
    void encryption(uint32_t which, uint8_t status, bool on) noexcept;
    void links(uint64_t now) noexcept;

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
    // The two links: 0 to the keyboard, 1 to the sensor.
    struct Link {
        bool up, encrypted;
        uint32_t waiting, got,
            wanted; // Packets not yet reported as done; the L2CAP packet that is being put together.
        uint8_t packet[1100];
    };
    Link link_[2];
    Keyboard keyboard_;
    Sensor sensor_;
    Say say_;
    uint64_t connect_us_, call_us_;
    uint32_t overruns_, calls_;
    bool le_connecting_, le_any_, call_waits_, secured_;
    uint8_t question_; // What the keyboard's side of a pairing waits for: 0, or the event that asked.
    uint8_t le_target_[6], own_type_, random_address_[6], accept_[6];
    uint8_t queue2_[4096];
    uint16_t seen_[160];
    uint32_t seen_count_;
};

} // namespace malum::bt::sim
