// SPDX-License-Identifier: MIT
#pragma once
/* The MT6893's I2C controllers, one owner for each bus (mt6893_i2c.cpp).
 *
 * Several drivers share a bus: I2C5 has the card's supplies, the main charger and the USB-C port controller. All of them
 * go through a Session, which holds its bus from the constructor to the destructor, so that a sequence of transfers
 * is not interrupted. Sessions of different buses do not wait for each other. A thread must not open a second session
 * of a bus that it holds.
 *
 * What may be written is a list, write_allowed(). Of the main charger it has the input limit and the battery's current
 * (mt6893_charge_policy.hpp) and the 5 V for the port (mt6893_port_power.hpp), and of the USB-C controller a few values of three
 * registers, and the messages of USB Power Delivery (mt6893_pd_proto.hpp); the second charger can only be switched off. The
 * speaker amplifiers have a second list, amplifier_write(), for the audio driver, and a lock: after forbid_amplifiers() they
 * can only be switched off. The touchscreen, alone on I2C0, has its seven messages (mt6893_touch_messages.hpp).
 *
 * The transactions are mt6893_twowire.hpp's. Sources of the hardware facts: there and in mt6893_i2c.cpp. */

#include <stddef.h>
#include <stdint.h>

#include "mt6893_charge_policy.hpp"
#include "mt6893_pd_proto.hpp"
#include "mt6893_port_power.hpp"
#include "mt6893_touch_messages.hpp"

namespace malum::mt6893_i2c {

enum class Bus : uint32_t { I2c3, I2c5, I2c7, I2c0 };
inline constexpr uint32_t kBuses = 4u;

inline constexpr uint8_t kCardSupplies = 0x64u;          /* I2C5: MT6360 LDO block */
inline constexpr uint8_t kAmplifiers[] = {0x58u, 0x5Au}; /* I2C7: AW87390, left and right */
inline constexpr uint8_t kAmplifierControl = 0x01u;      /* 0 = off */
inline constexpr uint8_t kSecondCharger = 0x1Au;         /* I2C3: SGM41513 */

/* A bare write, `data` starting with the register number. */
inline constexpr bool write_allowed(Bus bus, uint8_t address, const uint8_t *data, uint32_t length) noexcept {
    if (bus == Bus::I2c5 && address == mt6893_charge::kCharger)
        return length == 2u && (mt6893_charge::write_allowed(data[0], data[1]) ||
                                mt6893_port_power::boost_write_allowed(data[0], data[1]) ||
                                mt6893_pd::charger_write_allowed(data[0], data[1]));
    if (bus == Bus::I2c5 && address == mt6893_charge::kPort)
        return (length == 2u && (mt6893_charge::port_write_allowed(data[0], data[1]) ||
                                 mt6893_port_power::role_write_allowed(data[0], data[1]))) ||
               mt6893_pd::port_write_allowed(data, length);
    if (bus == Bus::I2c5) /* LDO3 and LDO5 control, LDO3 at 3.3 or 1.8 V: value, checksum, dummy.
                           * LDO2, the touchscreen's: 2.8 V and on, never off */
        return address == kCardSupplies && length == 4u &&
               (data[0] == 0x05u || data[0] == 0x0Bu ||
                (data[0] == 0x09u && (data[1] == 0xD0u || data[1] == 0x40u)) ||
                (data[0] == 0x11u && (data[1] & 0x4Fu) == 0x40u) || (data[0] == 0x15u && data[1] == 0x8Au));
    if (bus == Bus::I2c3) /* charging and 5 V off, watchdog off; the other bits as this chip has them */
        return address == kSecondCharger && length == 2u &&
               ((data[0] == 0x01u && (data[1] & 0x7Eu) == 0x0Au) ||
                (data[0] == 0x05u && (data[1] | 0x08u) == 0x8Fu));
    if (bus == Bus::I2c0)
        return address == mt6893_touch::kChipAddress && mt6893_touch::write_allowed(data, length);
    if (bus == Bus::I2c7) /* off, always. amplifier_write() has the rest. */
        return (address == kAmplifiers[0] || address == kAmplifiers[1]) && length == 2u &&
               data[0] == kAmplifierControl && data[1] == 0u;
    return false;
}

/* After a start without Linux: the clocks of a bus and its timing, at the speed that it has in Linux, and for I2C0 and I2C3
 * the pins. Before the first Session. False if its clock does not run. */
bool set_up_bus(Bus bus) noexcept;
/* This for every bus here. The first bootloader has set up the pins of I2C5 and I2C7. */
void set_up_buses() noexcept;
/* Session::show_speed() for a chip on each bus but the touchscreen's. */
void show_speeds() noexcept;

/* The amplifiers' settings are the vendor's data for these speakers, among them their limits of voltage and power. Another
 * value may destroy the speakers, and nothing in the chip's names says which direction is the safe one. So the values are
 * not in this repository: they come from a private file made on the device itself, as register and value in the order in which
 * they are written, and only the one known file counts. The last two pairs are "on" and its end. */
inline constexpr uint32_t kTuningPairs = 33u, kTuningBytes = 2u * kTuningPairs;
inline constexpr uint8_t kAmplifierOn = 0x07u;
#ifdef MALUM_HOST_TEST
inline uint64_t kTuningHash = 0u; /* of the made-up settings of a test */
#else
inline constexpr uint64_t kTuningHash = 0x72A9112CB4FC2E0Aull;
#endif

inline constexpr uint64_t tuning_hash(const uint8_t *pairs) noexcept { /* FNV-1a */
    uint64_t h = 0xCBF29CE484222325ull;
    for (uint32_t i = 0u; i < kTuningBytes; ++i)
        h = (h ^ pairs[i]) * 0x100000001B3ull;
    return h;
}

/* A write for the audio driver: a pair of the known settings, "on" among them. Session::write() lets "on" pass only when
 * all the others have been written to that amplifier since it was last switched off. */
inline constexpr bool amplifier_write(const uint8_t *tuning, uint8_t address, const uint8_t *data,
                                      uint32_t length) noexcept {
    if (!tuning || length != 2u || (address != kAmplifiers[0] && address != kAmplifiers[1])) return false;
    for (uint32_t i = 0u; i < kTuningPairs; ++i)
        if (tuning[2u * i] == data[0] && tuning[2u * i + 1u] == data[1]) return true;
    return false;
}

/* False: not the known settings, and amplifier_write() keeps refusing everything. `pairs` is copied. */
bool set_amplifier_tuning(const uint8_t *pairs, uint32_t bytes) noexcept;

/* From now on until the next boot I2C7 takes nothing but "off". Does not wait for the bus: a session that holds it is
 * refused its next write. */
void forbid_amplifiers() noexcept;
/* The same until it is taken back, while headphones play with a gain that is too loud for the speakers. Only
 * mt6893_pmic::end_loud_headphones() takes it back. */
void hold_amplifiers(bool held) noexcept;
bool amplifiers_forbidden() noexcept; /* either of the two */

class Session {
  public:
    static constexpr uint32_t kForever = ~0u;
    /* Waits at most `wait_ms` for the bus, then starts its clocks. The first session of a bus also brings its controller to
     * rest. `quiet`: failures are not logged, for a caller that polls and logs the first one itself. */
    explicit Session(Bus bus, uint32_t wait_ms = kForever, bool quiet = false) noexcept;
    ~Session() noexcept;
    Session(const Session &) = delete;
    Session &operator=(const Session &) = delete;

    bool ready() const noexcept { return ready_; }
    bool write(uint8_t address, const uint8_t *data, uint32_t length) noexcept;
    /* Write the register number, then read `length` bytes in the same transaction. */
    bool read(uint8_t address, uint8_t reg, uint8_t *data, uint32_t length) noexcept;
    /* Read up to 32 bytes in a transaction of their own, from where the chip stands after an earlier write. */
    bool receive(uint8_t address, uint8_t *data, uint32_t length) noexcept;
    /* The controller's events at the end of the last transaction, for a message. */
    uint32_t last_events() const noexcept;
    /* With malum_i2c_speed=1, for the log: how long one more byte takes, by reading 1 and 8 bytes 50 times each. With `reg_bytes` of 1
     * in one transaction with the register number; else for a chip that wants two. */
    void show_speed(uint8_t address, const uint8_t *reg, uint32_t reg_bytes) noexcept;

  private:
    mt6893_port_power::Empty empty_; /* see there: without it the port's 5 V do not go on */
    static void note_amplifier(uint8_t address, const uint8_t *data) noexcept;
    uint32_t bus_;
    bool held_ = false, ready_ = false;
};

} // namespace malum::mt6893_i2c
