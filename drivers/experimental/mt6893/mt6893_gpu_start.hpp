// SPDX-License-Identifier: MIT
//
// MT6893 GPU: starts its PLL, switches its seven power islands on, opens the
// bus in front of it and makes the first settings.
//
// Freestanding C++20. No global state, no allocation, no library.
//
// The caller passes an object with
//   uint32_t read(Area area, uint32_t offset)
//   void     write(Area area, uint32_t offset, uint32_t value)
//   uint64_t now_us()
//   void     wait_us(uint32_t)   waits at least that long, may sleep
//
// True before each call, and the caller's part: the supplies of the GPU and
// of its SRAM are on and steady, the GPU gets 26 MHz, and nothing uses it.
//
// Nothing here can switch a part off: there is no such value and no such
// path. After a failure nothing more is written.

#pragma once

#include <stddef.h>
#include <stdint.h>

namespace malum::mt6893_gpu_start {

// The four blocks of registers, with the address of each.
enum class Area : uint8_t {
    power,    // 0x10006000, power controller
    bus,      // 0x10001000, bus protection
    pll,      // 0x1000C000, PLLs
    settings, // 0x13FBF000, settings next to the GPU
};

enum class Failure : uint8_t {
    none,
    rate, // refused, nothing was touched
    pll,
    power_switch,
    sram,   // the SRAM of an island does not report itself on
    island, // the control of an island is not as it should be, or a
            // switch has opened again before the end of the reset
    bus,
    settings, // a setting does not read back
};

struct Result {
    bool fine;
    Failure failure;
    int8_t island;   // 0 to 6, or -1 if it is not about an island
    uint32_t offset; // the register that `value` was read from
    uint32_t value;  // its last value; for a refused rate, the rate
    // The longest wait for the sign of an SRAM, for the log. 0 if none. From
    // the request or the end of the reset, whichever came later.
    uint32_t sram_us;
};

namespace detail {

inline constexpr Result all_fine{true, Failure::none, -1, 0, 0, 0};

constexpr Result failed(Failure what, int island, uint32_t offset, uint32_t value) {
    return {false, what, static_cast<int8_t>(island), offset, value, 0};
}

// Times in microseconds.
inline constexpr uint32_t switch_limit = 30000;
inline constexpr uint32_t sram_limit = 30000;
inline constexpr uint32_t pll_power_limit = 1000;
inline constexpr uint32_t bus_limit = 1000;
inline constexpr uint32_t between_switches = 50;
inline constexpr uint32_t pll_settle = 50;

// Looks until it is true. The limit is counted in microseconds that were
// really waited, so a thread that was away for long can not use it up, and
// there is one more look after the last wait. Short steps first, because the
// normal case is about 10 us; after a millisecond the thread may sleep.
template <class Hardware, class Look> bool wait_until(Hardware &hw, uint32_t limit, Look look) {
    for (uint32_t waited = 0; waited < limit;) {
        if (look()) return true;
        const uint32_t step = waited < 1000 ? 10 : 1000;
        hw.wait_us(step);
        waited += step;
    }
    return look();
}

// ---- PLL ----

inline constexpr uint32_t pll_run = 0x268;
inline constexpr uint32_t pll_value = 0x26C;
inline constexpr uint32_t pll_power = 0x274;

inline constexpr uint32_t run_bit = 1u << 0;
inline constexpr uint32_t multiplier_bits = 0x003FFFFF;
inline constexpr uint32_t divider_bits = 0x07000000;
inline constexpr uint32_t rate_bits = multiplier_bits | divider_bits;
inline constexpr uint32_t take_over = 1u << 31;
inline constexpr uint32_t supplied = 1u << 0;
inline constexpr uint32_t pll_isolated = 1u << 1;
inline constexpr uint32_t supply_there = 1u << 31;

// A rate within the limits. The only way to get one is the check, and the
// only write to the PLL's value takes one, so no other rate can be set.
class SafeRate {
  public:
    static constexpr bool check(uint32_t rate) {
        // Frequencies as MHz * 2^14, so that nothing is rounded.
        const uint64_t before = uint64_t{26} * (rate & multiplier_bits);
        const uint32_t divider = (rate & divider_bits) >> 24;
        return before >= uint64_t{1500} << 14 && before <= uint64_t{3800} << 14 &&
               before <= uint64_t{836} << (14 + divider);
    }

    // Makes `good` false, and holds no rate, if the limits do not allow it.
    constexpr SafeRate(uint32_t rate, bool &good) : bits(check(rate) ? rate & rate_bits : 0) {
        good = bits != 0;
    }

    constexpr bool is_in(uint32_t reg) const { return bits && (reg & rate_bits) == bits; }

    template <class Hardware> void set(Hardware &hw) const {
        if (bits)
            hw.write(Area::pll, pll_value, (hw.read(Area::pll, pll_value) & ~rate_bits) | bits | take_over);
    }

  private:
    uint32_t bits;
};

// Supply there, not isolated, right values: what has to hold before the PLL
// is told to run, and while it runs.
template <class Hardware> Result judge_pll(Hardware &hw, const SafeRate &rate) {
    const uint32_t power = hw.read(Area::pll, pll_power);
    if ((power & (supplied | pll_isolated | supply_there)) != (supplied | supply_there))
        return failed(Failure::pll, -1, pll_power, power);
    // Bit 31 may read as anything here and is not looked at.
    const uint32_t value = hw.read(Area::pll, pll_value);
    if (!rate.is_in(value)) return failed(Failure::pll, -1, pll_value, value);
    return all_fine;
}

// ---- Islands ----

inline constexpr int islands = 7;
inline constexpr uint32_t power_key = 0x000;
inline constexpr uint32_t power_key_value = 0x0B160001;
inline constexpr uint32_t first_closed = 0x16C;
inline constexpr uint32_t second_closed = 0x170;

inline constexpr uint32_t out_of_reset = 1u << 0;
inline constexpr uint32_t isolated = 1u << 1;
inline constexpr uint32_t first_switch = 1u << 2;
inline constexpr uint32_t second_switch = 1u << 3;
inline constexpr uint32_t clock_stopped = 1u << 4;
inline constexpr uint32_t sram_off = 1u << 8;
inline constexpr uint32_t sram_is_off = 1u << 12;

inline constexpr uint32_t control_ones = out_of_reset | first_switch | second_switch;
inline constexpr uint32_t control_zeros = isolated | clock_stopped | sram_off;

constexpr uint32_t control_of(int island) {
    return 0x308 + 4 * static_cast<uint32_t>(island);
}
constexpr uint32_t closed_bit(int island) {
    return 1u << (2 + island);
}

template <class Hardware> bool closed(Hardware &hw, uint32_t reg, int island) {
    return (hw.read(Area::power, reg) & closed_bit(island)) != 0;
}

// May the reset of this island end? Both switches closed, no isolation, the
// clock on. Reads only, and says nothing about the SRAM.
template <class Hardware> Result judge_ready(Hardware &hw, int island) {
    constexpr uint32_t signs[] = {first_closed, second_closed};
    for (uint32_t reg : signs) {
        const uint32_t value = hw.read(Area::power, reg);
        if (!(value & closed_bit(island))) return failed(Failure::island, island, reg, value);
    }
    const uint32_t control = hw.read(Area::power, control_of(island));
    if (control & (isolated | clock_stopped))
        return failed(Failure::island, island, control_of(island), control);
    return all_fine;
}

// Is this island on, by all of its signs? The one of the SRAM comes last: it
// is judged only if the control shows that the reset has ended. Reads only.
template <class Hardware> Result judge_island(Hardware &hw, int island) {
    constexpr uint32_t signs[] = {first_closed, second_closed};
    for (uint32_t reg : signs) {
        const uint32_t value = hw.read(Area::power, reg);
        if (!(value & closed_bit(island))) return failed(Failure::power_switch, island, reg, value);
    }
    const uint32_t control = hw.read(Area::power, control_of(island));
    if ((control & (control_ones | control_zeros)) != control_ones)
        return failed(Failure::island, island, control_of(island), control);
    if (control & sram_is_off) return failed(Failure::sram, island, control_of(island), control);
    return all_fine;
}

// The controls of the islands. The two kinds of change that it knows, one bit
// at a time towards "on", are the only writes to the power controller.
template <class Hardware> class IslandControl {
  public:
    explicit IslandControl(Hardware &hardware) : hw(hardware) {}

    void raise(int island, uint32_t bit) { change(island, bit & control_ones, 0); }
    void lower(int island, uint32_t bit) { change(island, 0, bit & control_zeros); }

  private:
    Hardware &hw;
    bool unlocked = false;

    void change(int island, uint32_t set, uint32_t clear) {
        const uint32_t old = hw.read(Area::power, control_of(island));
        const uint32_t wanted = (old | set) & ~clear;
        if (wanted == old) return;
        // The key only if there is something to write, so that a GPU that is
        // on already sees no write at all.
        if (!unlocked) hw.write(Area::power, power_key, power_key_value);
        unlocked = true;
        hw.write(Area::power, control_of(island), wanted);
    }
};

template <class Hardware>
Result switch_on(Hardware &hw, IslandControl<Hardware> &control, int island, uint32_t &sram_us) {
    if (judge_island(hw, island).fine) return all_fine;

    // The first switch, its sign, a pause, then the second one: gentler to
    // the supply than both at once.
    control.raise(island, first_switch);
    if (!wait_until(hw, switch_limit, [&] { return closed(hw, first_closed, island); }))
        return failed(Failure::power_switch, island, first_closed, hw.read(Area::power, first_closed));
    hw.wait_us(between_switches);
    control.raise(island, second_switch);
    if (!wait_until(hw, switch_limit, [&] { return closed(hw, second_closed, island); }))
        return failed(Failure::power_switch, island, second_closed, hw.read(Area::power, second_closed));

    // Both at the same time, right before the isolation goes.
    const uint32_t first = hw.read(Area::power, first_closed);
    if (!(first & closed_bit(island))) return failed(Failure::power_switch, island, first_closed, first);

    // Isolation before the clock: nothing inside moves yet while the border
    // to the neighbors opens. The sheet knows no reason for either order.
    control.lower(island, isolated);
    control.lower(island, clock_stopped);

    // The reset ends only if a read shows that all is as asked for. An island
    // in reset may keep the sign of its SRAM forever, so nothing up to here
    // looks at it.
    if (const Result ready = judge_ready(hw, island); !ready.fine) return ready;
    control.raise(island, out_of_reset);
    uint32_t last = hw.read(Area::power, control_of(island));
    if ((last & (out_of_reset | isolated | clock_stopped)) != out_of_reset)
        return failed(Failure::island, island, control_of(island), last);

    // The SRAM after the end of the reset: only then its sign means something.
    // An island left by an earlier failure may have been asked already; then
    // this writes nothing, and the time counts from the end of the reset.
    control.lower(island, sram_off);
    const uint64_t from = hw.now_us();
    const bool sram_on = wait_until(hw, sram_limit, [&] {
        last = hw.read(Area::power, control_of(island));
        return !(last & sram_is_off);
    });
    const uint64_t took = hw.now_us() - from;
    if (took > sram_us) sram_us = took > 0xFFFFFFFF ? 0xFFFFFFFF : static_cast<uint32_t>(took);
    if (!sram_on) return failed(Failure::sram, island, control_of(island), last);
    return judge_island(hw, island);
}

// ---- Bus ----

struct Protection {
    uint32_t state;   // read: 1 = held back
    uint32_t release; // write 1 to release
    uint32_t bits;    // those of the GPU
};

// By address. No reason for another order could be found: with an idle GPU
// no transfer is under way.
inline constexpr Protection protections[] = {
    {0x220, 0x2A4, 1u << 21 | 1u << 22},
    {0x250, 0x2AC, 1u << 19 | 1u << 20 | 1u << 21},
    {0x710, 0x718, 1u << 5 | 1u << 6 | 1u << 7},
    {0xBB4, 0xBBC, 1u << 17 | 1u << 19},
};

template <class Hardware> Result judge_bus(Hardware &hw) {
    for (const Protection &p : protections) {
        const uint32_t value = hw.read(Area::bus, p.state);
        if (value & p.bits) return failed(Failure::bus, -1, p.state, value);
    }
    return all_fine;
}

// ---- Settings ----

inline constexpr uint32_t gpu_clock_release = 0x008;
inline constexpr uint32_t time_stamp = 0x130;

struct Setting {
    uint32_t offset;
    uint32_t ones;
    uint32_t zeros;
};

// By address; no order is known to matter.
inline constexpr Setting shared_settings[] = {
    {0x020, 0xFu << 22, 0},         {0x024, 1u << 0, 0}, {0x02C, 0xFu << 12, 0},
    {0x0B0, 0, 7u << 8 | 1u << 19}, {0x0B4, 1u << 4, 0},
};

} // namespace detail

// Makes the PLL run with `rate`: bits 26:24 and 21:0 as in its register,
// other bits are ignored. A PLL that runs is not stopped, and one that runs
// with the right values is not touched.
template <class Hardware> Result run_pll(Hardware &hw, uint32_t rate) {
    using namespace detail;
    bool good = false;
    const SafeRate safe(rate, good);
    if (!good) return failed(Failure::rate, -1, pll_value, rate);

    const bool ran = hw.read(Area::pll, pll_run) & run_bit;

    uint32_t power = hw.read(Area::pll, pll_power);
    if (!(power & supplied)) hw.write(Area::pll, pll_power, power | supplied);
    if (!wait_until(hw, pll_power_limit, [&] {
            power = hw.read(Area::pll, pll_power);
            return (power & supplied) && (power & supply_there);
        }))
        return failed(Failure::pll, -1, pll_power, power);
    if (power & pll_isolated) hw.write(Area::pll, pll_power, power & ~pll_isolated);

    // A PLL that stood still gets its values in any case: what the register
    // shows may never have been taken over.
    if (!ran || !safe.is_in(hw.read(Area::pll, pll_value))) safe.set(hw);

    // Read back before it is told to run, so that it can not start isolated
    // or at a frequency that nobody asked for.
    if (const Result ready = judge_pll(hw, safe); !ready.fine) return ready;
    if (const uint32_t run = hw.read(Area::pll, pll_run); !(run & run_bit))
        hw.write(Area::pll, pll_run, run | run_bit);

    // Also without a write: a call that failed may have been just before.
    hw.wait_us(pll_settle);

    if (const uint32_t run = hw.read(Area::pll, pll_run); !(run & run_bit))
        return failed(Failure::pll, -1, pll_run, run);
    return judge_pll(hw, safe);
}

// All seven islands on, then the bus open. What is on already is not touched.
template <class Hardware> Result power_up(Hardware &hw) {
    using namespace detail;
    uint32_t sram_us = 0;
    IslandControl<Hardware> control(hw);

    // 0 is the bridge to the rest of the chip, 1 is what the cores share, 2
    // to 6 hold the cores. Each needs the ones before it; among 2 to 6 this
    // is the only order that has run.
    for (int island = 0; island < islands; ++island) {
        Result result = switch_on(hw, control, island, sram_us);
        if (!result.fine) {
            result.sram_us = sram_us;
            return result;
        }
    }

    // The bus last, so that whatever comes through finds somebody to answer.
    for (const Protection &p : protections) {
        const uint32_t held = hw.read(Area::bus, p.state) & p.bits;
        if (!held) continue;
        if (Result result = judge_island(hw, 1); !result.fine) {
            result.sram_us = sram_us;
            return result;
        }
        hw.write(Area::bus, p.release, held);
        uint32_t last = 0;
        if (!wait_until(hw, bus_limit, [&] {
                last = hw.read(Area::bus, p.state);
                return !(last & p.bits);
            })) {
            Result result = failed(Failure::bus, -1, p.state, last);
            result.sram_us = sram_us;
            return result;
        }
    }

    // One look at everything at the end, for a success that is true now.
    Result result = all_fine;
    for (int island = 0; island < islands && result.fine; ++island)
        result = judge_island(hw, island);
    if (result.fine) result = judge_bus(hw);
    result.sram_us = sram_us;
    return result;
}

// The settings next to the GPU. Without islands 0 and 1 and an open bus an
// access there would never end, so it is refused before the first one.
template <class Hardware> Result apply_settings(Hardware &hw) {
    using namespace detail;
    for (int island = 0; island < 2; ++island)
        if (const Result result = judge_island(hw, island); !result.fine) return result;
    if (const Result result = judge_bus(hw); !result.fine) return result;

    // The GPU's clock first, in case a setting needs it; not known to matter.
    // Written always: a register that clears tells nothing when read.
    hw.write(Area::settings, gpu_clock_release, 1);
    for (const Setting &s : shared_settings)
        hw.write(Area::settings, s.offset, (hw.read(Area::settings, s.offset) | s.ones) & ~s.zeros);
    hw.write(Area::settings, time_stamp, 3);

    // Looked at only after all are written, so that one that does not stay
    // does not keep the others from being made.
    for (const Setting &s : shared_settings) {
        const uint32_t value = hw.read(Area::settings, s.offset);
        if ((value & s.ones) != s.ones || (value & s.zeros))
            return failed(Failure::settings, -1, s.offset, value);
    }
    return all_fine;
}

} // namespace malum::mt6893_gpu_start
