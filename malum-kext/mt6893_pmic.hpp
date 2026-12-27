#pragma once
/* The MT6359 power chip behind the MT6893's "pwrap" (mt6893_pmic.cpp): the only way to it, for every driver that needs
 * it. A Session holds the interface from its constructor to its destructor; a thread must not open a second one. */

#include <stdint.h>

namespace malum::mt6893_pmic {

/* Everything that may be written, by owner. The other regulators, the charger detection and the power hold bit live in the
 * same chip, and it feeds the processors and the memory: add to these lists with care.
 *
 * This is not every power chip register that the kext writes. The GPU's driver also writes the MT6315 no. 7, over SPMI
 * and past this class: 0x1440 (switches) and 0x1449 (voltage), in pmic_change() of mt6893_gpu_power.hpp, with a list of
 * its own there. Bit 2 of 0x1440 is the supply of the Cortex-A55 cores. */

/* mt6893_safety.cpp: the gauge's read latch, and the request for a battery voltage sample. */
inline constexpr bool safety_write(uint16_t reg, uint16_t mask, uint16_t) noexcept {
    return (reg == 0x0D0Au && (mask & ~0x0009u) == 0u) || (reg == 0x1108u && mask == 0x0001u);
}

/* mt6893_gpu_power.hpp: voltage and switch of vsram_others, which supplies the GPU's memories. */
inline constexpr bool gpu_write(uint16_t reg, uint16_t mask, uint16_t value) noexcept {
    return (reg == 0x1B48u && mask == 0x007Fu && value == 0x0028u) || /* 750 mV and nothing else */
           (reg == 0x1F08u && mask == 0x0001u && value == 0x0001u);   /* on, never off */
}

/* mt6893_connsys_power.hpp: the four supplies of Wi-Fi and Bluetooth. Their set and clear registers act on the written
 * ones, so they take only whole words: a read-modify-write would act on the bits that were read, too. */
inline constexpr bool radio_write(uint16_t reg, uint16_t mask, uint16_t value) noexcept {
    const bool whole = mask == 0xFFFFu;
    switch (reg) {
    case 0x1C2Eu: /* VCN18 */
    case 0x1C1Cu: /* VCN13: on or off, and low power allowed */
        return mask == 1u || (mask == 2u && value == 2u);
    case 0x1C36u: /* VCN18: enable set, mode clear */
    case 0x1C3Eu:
    case 0x1C24u: /* VCN13: the same */
    case 0x1C2Cu:
        return whole && value == 0x00F0u;
    case 0x202Eu: /* VCN13: 1.3 V */
        return mask == 0x0F0Fu && value == 0x0400u;
    case 0x1BE2u: /* VCN33_1 */
    case 0x1C08u: /* VCN33_2: only low power not allowed; the hardware switches them */
        return mask == 2u && value == 0u;
    case 0x1BEAu: /* VCN33_1: enable set, enable clear, mode clear */
    case 0x1BECu:
    case 0x1BF2u:
        return whole && value == 0x0060u;
    case 0x1C10u: /* VCN33_2: the same */
    case 0x1C12u:
    case 0x1C18u:
        return whole && value == 0x0040u;
    case 0x1F98u: /* VCN33_1 and VCN33_2: 3.3 V */
    case 0x1F9Cu:
        return mask == 0x0F00u && value == 0x0D00u;
    default:
        return false;
    }
}

inline constexpr bool write_allowed(uint16_t reg, uint16_t mask, uint16_t value) noexcept {
    return mask != 0u && (value & ~mask) == 0u &&
           (safety_write(reg, mask, value) || gpu_write(reg, mask, value) || radio_write(reg, mask, value));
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
