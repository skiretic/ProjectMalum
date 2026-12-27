#pragma once
/* The MT6359 power chip behind the MT6893's "pwrap" (mt6893_pmic.cpp): the only way to it, for every driver that needs
 * it. A Session holds the interface from its constructor to its destructor; a thread must not open a second one. */

#include <stdint.h>

namespace malum::mt6893_pmic {

/* What may be written: the gauge's read latch and the request for a battery voltage sample. Regulators, the charger
 * detection and the power hold bit live in the same chip: add to this list with care. */
inline constexpr bool write_allowed(uint16_t reg, uint16_t mask) noexcept {
    return mask != 0u && ((reg == 0x0D0Au && (mask & ~0x0009u) == 0u) || (reg == 0x1108u && mask == 0x0001u));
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
    /* For a driver that has rails of its own, with a list that knows the values too. A full `mask` writes without reading
     * first, for the registers that set or clear the written bits. */
    using Allowed = bool (*)(const void *context, uint16_t reg, uint16_t mask, uint16_t value);
    bool update(uint16_t reg, uint16_t mask, uint16_t value, Allowed allowed, const void *context) noexcept;

  private:
    bool store(uint16_t reg, uint16_t mask, uint16_t value) noexcept;
    bool held_ = false, ready_ = false;
};

} // namespace malum::mt6893_pmic
