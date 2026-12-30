// SPDX-License-Identifier: MIT
#pragma once
/* Sets up the temperature sensors in the chip (LVTS) after a start without Linux. After Linux they go on measuring, and
 * nothing here runs. The first bootloader does not use them, and there is no reset: the chip's own controllers might read
 * them.
 *
 * From Linux's drivers/thermal/mediatek/lvts_thermal.c (GPL-2.0) with its MT6893 part by wuer2023, which is not in
 * mainline. lvts_count() and lvts_set_up() follow it step by step. To be rewritten from the facts alone. */

#include "malum_platform.hpp"
#include "mt6893_safety_proto.hpp"

namespace malum::mt6893_safety {

inline constexpr uint32_t kLvtsPeriod = 0x04u, kLvtsIntervals = 0x08u, kLvtsInterrupts = 0x0Cu;
inline constexpr uint32_t kLvtsFilter = 0x38u, kLvtsState = 0x3Cu, kLvtsOrder = 0x40u, kLvtsRounding = 0x48u;
inline constexpr uint32_t kLvtsId = 0x4Cu, kLvtsCommand = 0x50u, kLvtsReply = 0xB0u;
inline constexpr uint32_t kLvtsStateBusy = 1u << 10 | 1u << 7 | 1u << 0;
inline constexpr uint32_t kLvtsCommandBusy = 1u << 24, kLvtsCounting = 1u << 25;
inline constexpr uint32_t kLvtsConnected = 1u << 7;

/* The analog part has registers of its own, behind the command register. */
template <class Region> bool lvts_command(const Region &r, uint32_t base, uint32_t command) noexcept {
    r.wr32(base + kLvtsCommand, command);
    udelay(4u);
    return platform::wait_us_until(200u, 2u,
                                   [&] { return (r.rd32(base + kLvtsCommand) & kLvtsCommandBusy) == 0u; });
}
template <class Region>
bool lvts_analog(const Region &r, uint32_t base, uint32_t reg, uint32_t value) noexcept {
    return lvts_command(r, base, 0x81030000u | reg << 8 | value);
}

/* How often the sensor's oscillator beats in a fixed time. False: the controller does not answer. */
template <class Region>
bool lvts_count(const Region &r, uint32_t base, uint32_t sensor, uint32_t &count) noexcept {
    struct Step {
        uint8_t reg, value;
    };
    const Step before[] = {{0x0Du, static_cast<uint8_t>(sensor)},
                           {0x06u, 0x78u},
                           {0x07u, 0xA6u},
                           {0x08u, 0xF5u},
                           {0x08u, 0xFCu},
                           {0x08u, 0xF5u}};
    for (const Step &s : before)
        if (!lvts_analog(r, base, s.reg, s.value)) return false;
    udelay(15u);
    if (!lvts_analog(r, base, 0x03u, 0x02u)) return false;
    udelay(35u);
    if (!platform::wait_us_until(200u, 2u,
                                 [&] { return (r.rd32(base + kLvtsCommand) & kLvtsCounting) == 0u; }))
        return false;
    if (!lvts_command(r, base, 0x81020000u)) return false;
    count = r.rd32(base + kLvtsReply) & 0xFFFFFFu;
    udelay(5u);
    return lvts_analog(r, base, 0x08u, 0xF1u);
}

/* One controller, its clock gate open. False: it is left not measuring, and read_soc() counts its sensors as missing.
 * `replaced` counts the sensors for which the factory's count was taken. */
template <class Region>
bool lvts_set_up(const Region &r, uint32_t base, uint32_t sensors, const uint32_t *gain, uint32_t clock,
                 uint32_t &replaced) noexcept {
    constexpr uint32_t kConnect[] = {0x8103FFFFu, 0x8502FC55u};
    constexpr struct {
        uint8_t reg, value;
    } kStart[] = {{0x03u, 0x00u}, {0x04u, 0x20u}, {0x05u, 0x00u}, {0x0Au, 0xC4u}, {0x0Cu, 0x7Cu},
                  {0x09u, 0x8Du}, {0x08u, 0xF5u}, {0x08u, 0xFCu}, {0x08u, 0xF5u}, {0x07u, 0xA6u}};
    r.wr32(base + kLvtsClock, 1u);
    r.wr32(base + kLvtsEnable, 0u);
    (void)platform::wait_us_until(200u, 2u,
                                  [&] { return (r.rd32(base + kLvtsState) & kLvtsStateBusy) == 0u; });
    for (const uint32_t command : kConnect)
        if (!lvts_command(r, base, command)) return false;
    if ((r.rd32(base + kLvtsId) & kLvtsConnected) == 0u) return false;
    for (const auto &s : kStart)
        if (!lvts_analog(r, base, s.reg, s.value)) return false;

    uint32_t scale[4] = {};
    if (!lvts_analog(r, base, 0x0Eu, 0x00u)) return false;
    for (uint32_t i = 0u; i < sensors; ++i) {
        uint32_t count = 0u;
        if (!lvts_count(r, base, i, count)) return false;
        const uint32_t used = clock_count(count, clock);
        if (used != count) ++replaced;
        scale[i] = static_cast<uint32_t>(static_cast<uint64_t>(used) * gain[i] >> 14);
    }
    if (!lvts_analog(r, base, 0x0Du, 0x10u)) return false; /* back to choosing the sensor itself */

    for (uint32_t i = 0u; i < 4u; ++i)
        r.wr32(base + kLvtsScale + 4u * i, scale[i]);
    r.wr32(base + kLvtsOrder, 0x13121110u);
    r.wr32(base + kLvtsRounding, 0x300u);
    if (!lvts_analog(r, base, 0x06u, 0xB8u)) return false;
    r.wr32(base + kLvtsFilter, 0x492u);         /* of 4 samples, the middle two */
    r.wr32(base + kLvtsPeriod, 0x0010000Cu);    /* 12 * 256 / 26 MHz = 118 us, */
    r.wr32(base + kLvtsIntervals, 0x00010001u); /* one of them between any two samples */
    r.wr32(base + kLvtsInterrupts, 0u);
    r.wr32(base + kLvtsEnable, 1u << 9 | ((1u << sensors) - 1u));
    for (uint32_t i = 0u; i < sensors; ++i)
        if (r.rd32(base + kLvtsScale + 4u * i) != scale[i]) return false;
    return true;
}

} // namespace malum::mt6893_safety
