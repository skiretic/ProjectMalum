#pragma once
/* The MT6893's I2C controllers, one owner for each bus (mt6893_i2c.cpp).
 *
 * Several drivers share a bus: I2C5 has the card's supplies, the main charger and the USB-C port controller. All of them
 * go through a Session, which holds its bus from the constructor to the destructor, so that a sequence of transfers
 * is not interrupted. Sessions of different buses do not wait for each other. A thread must not open a second session
 * of a bus that it holds.
 *
 * What may be written is a list, write_allowed(). Of the main charger it has the input limit and the battery's current, within
 * the limits of mt6893_charge_policy.hpp, and of the USB-C controller and the second charger nothing. */

#include <stddef.h>
#include <stdint.h>

#include "mt6893_charge_policy.hpp"

namespace malum::mt6893_i2c {

enum class Bus : uint32_t { I2c3, I2c5, I2c7 };
inline constexpr uint32_t kBuses = 3u;

inline constexpr uint8_t kCardSupplies = 0x64u;          /* I2C5: MT6360 LDO block */
inline constexpr uint8_t kAmplifiers[] = {0x58u, 0x5Au}; /* I2C7: AW87390, left and right */
inline constexpr uint8_t kAmplifierControl = 0x01u;      /* 0 = off */
inline constexpr uint8_t kSecondCharger = 0x1Au;         /* I2C3: SGM41513 */

/* A bare write, `data` starting with the register number. */
inline constexpr bool write_allowed(Bus bus, uint8_t address, const uint8_t *data, uint32_t length) noexcept {
    if (bus == Bus::I2c5 && address == mt6893_charge::kCharger)
        return length == 2u && mt6893_charge::write_allowed(data[0], data[1]);
    if (bus == Bus::I2c5) /* LDO3 and LDO5 control, LDO3 at 3.3 or 1.8 V: value, checksum, dummy */
        return address == kCardSupplies && length == 4u &&
               (data[0] == 0x05u || data[0] == 0x0Bu ||
                (data[0] == 0x09u && (data[1] == 0xD0u || data[1] == 0x40u)));
    if (bus == Bus::I2c7) /* nothing but off, until there is an audio driver with its limits */
        return (address == kAmplifiers[0] || address == kAmplifiers[1]) && length == 2u &&
               data[0] == kAmplifierControl && data[1] == 0u;
    return false;
}

/* After a start without Linux: the clocks of a bus and its timing, at the speed that it has in Linux. Before the first
 * Session. False if its clock does not run. */
bool set_up_bus(Bus bus) noexcept;
/* This for every bus here, and the pins of I2C3. The first bootloader has set up the pins of the other two. */
void set_up_buses() noexcept;

class Session {
  public:
    static constexpr uint32_t kForever = ~0u;
    /* Waits at most `wait_ms` for the bus, then starts its clocks and resets its controller. `quiet`: failures are not
     * logged, for a caller that polls and logs the first one itself. */
    explicit Session(Bus bus, uint32_t wait_ms = kForever, bool quiet = false) noexcept;
    ~Session() noexcept;
    Session(const Session &) = delete;
    Session &operator=(const Session &) = delete;

    bool ready() const noexcept { return ready_; }
    bool write(uint8_t address, const uint8_t *data, uint32_t length) noexcept;
    /* Write the register number, then read `length` bytes in the same transaction. */
    bool read(uint8_t address, uint8_t reg, uint8_t *data, uint32_t length) noexcept;

  private:
    uint32_t bus_;
    bool held_ = false, ready_ = false;
};

} // namespace malum::mt6893_i2c
