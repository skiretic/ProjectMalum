#pragma once
/* The MT6359 power chip behind the MT6893's "pwrap" (mt6893_pmic.cpp): the only way to it, for every driver that needs
 * it. A Session holds the interface from its constructor to its destructor; a thread must not open a second one. */

#include <stdint.h>

namespace malum::mt6893_pmic {

/* What may be written: the gauge's read latch, the request for a battery voltage sample, and the voltage and the switch
 * of vsram_others, which supplies the GPU's memories (mt6893_gpu_power.hpp). The other regulators, the charger
 * detection and the power hold bit live in the same chip: add to this list with care.
 *
 * This is not every power chip register that the kext writes. The GPU's driver also writes the MT6315 no. 7, over SPMI
 * and past this class: 0x1440 (switches) and 0x1449 (voltage), in pmic_change() of mt6893_gpu_power.hpp, with a list of
 * its own there. Bit 2 of 0x1440 is the supply of the Cortex-A55 cores. */
inline constexpr bool write_allowed(uint16_t reg, uint16_t mask, uint16_t value) noexcept {
    return mask != 0u && (value & ~mask) == 0u &&
           ((reg == 0x0D0Au && (mask & ~0x0009u) == 0u) || (reg == 0x1108u && mask == 0x0001u) ||
            (reg == 0x1B48u && mask == 0x007Fu && value == 0x0028u) || /* 750 mV and nothing else */
            (reg == 0x1F08u && mask == 0x0001u && value == 0x0001u));  /* on, never off */
}

class Session {
  public:
    static constexpr uint32_t kForever = ~0u;
    explicit Session(uint32_t wait_ms = kForever) noexcept;
    ~Session() noexcept;
    Session(const Session &) = delete;
    Session &operator=(const Session &) = delete;

    bool ready() const noexcept { return ready_; }
    bool read(uint16_t reg, uint16_t &value) noexcept;
    /* Changes only the bits of `mask`. */
    bool update(uint16_t reg, uint16_t mask, uint16_t value) noexcept;
    /* The same, but nothing is written unless the register still reads as `expected`: a wrong answer from the chip
     * must not become the other bits of a regulator's register. */
    bool update_from(uint16_t expected, uint16_t reg, uint16_t mask, uint16_t value) noexcept;

  private:
    bool change(const uint16_t *expected, uint16_t reg, uint16_t mask, uint16_t value) noexcept;
    bool held_ = false, ready_ = false;
};

} // namespace malum::mt6893_pmic
