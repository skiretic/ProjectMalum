// SPDX-License-Identifier: MIT
//
// MT6893 audio: switches the power island of the audio block on and opens its
// bus, or says why not.
//
// Freestanding C++20. No global state, no allocation, no library. Uses the
// island code of mt6893_gpu_start.hpp: the two islands work alike.
//
// The caller passes an object with
//   uint32_t read(Area area, uint32_t offset)
//   void     write(Area area, uint32_t offset, uint32_t value)
//   uint64_t now_us()
//   void     wait_us(uint32_t)   waits at least that long, may sleep
//
// The caller has the clocks running, holds a lock around each call and counts
// the users. Nothing is counted or remembered here: the signs are looked at
// each time, and an island in use sees no write at all.
//
// There is no way to switch the island off, on purpose. After a failure
// nothing more is written, and the audio block must not be touched.

#pragma once

#include <stddef.h>
#include <stdint.h>

#include "mt6893_gpu_start.hpp"

namespace malum::mt6893_audio_island {

enum class Area : uint8_t {
    power,  // 0x10006000, power controller
    bus,    // 0x10001000, bus protection and two clock gates
    clocks, // 0x10000000, one clock gate; only ever read
};

enum class Failure : uint8_t {
    none,
    clock, // one of the three clocks is stopped
    power_switch,
    sram,   // the SRAM does not report itself on
    island, // the control is not as it should be
    bus,
};

struct Result {
    bool fine;
    bool was_on; // the island was on already, by all of its signs
    Failure failure;
    uint32_t offset;  // the register that `value` was read from
    uint32_t value;   // its last value
    uint32_t found;   // the island's control before anything was changed
    uint32_t sram_us; // how long the sign of the SRAM took; 0 if was_on
};

namespace detail {

namespace gpu = mt6893_gpu_start;

// The controls stand in one row and the signs in the same order, so this
// island is number 19 for the shared code.
inline constexpr int island = 19;
static_assert(gpu::detail::control_of(island) == 0x354);
static_assert(gpu::detail::closed_bit(island) == 1u << 21);

inline constexpr uint32_t control = 0x354;
inline constexpr uint32_t protection_state = 0x724;
inline constexpr uint32_t protection_release = 0x718;
inline constexpr uint32_t protection_bit = 1u << 4;
inline constexpr uint32_t protection_limit = 1000;

struct Gate {
    Area area;
    uint32_t offset;
    uint32_t stopped;
};

// The clocks that the island needs. The one for the audio functions is not
// among them.
inline constexpr Gate gates[] = {
    {Area::bus, 0x94, 1u << 25},
    {Area::bus, 0xAC, 1u << 4},
    {Area::clocks, 0x90, 1u << 7},
};

struct Finding {
    Failure failure;
    uint32_t offset;
    uint32_t value;
};

inline constexpr Finding nothing_wrong{Failure::none, 0, 0};

template <class Hardware> Finding look_at_clocks(Hardware &hw) {
    for (const Gate &gate : gates) {
        const uint32_t value = hw.read(gate.area, gate.offset);
        if (value & gate.stopped) return {Failure::clock, gate.offset, value};
    }
    return nothing_wrong;
}

template <class Hardware> Finding look_at_bus(Hardware &hw) {
    const uint32_t value = hw.read(Area::bus, protection_state);
    if (value & protection_bit) return {Failure::bus, protection_state, value};
    return nothing_wrong;
}

// What the shared code sees: the power controller and the time. It has no way
// to another block. Each write needs the three clocks; if one has stopped
// meanwhile, that write and all later ones are left out.
template <class Hardware> class PowerView {
  public:
    explicit PowerView(Hardware &hardware) : hw(hardware) {}

    uint32_t read(gpu::Area, uint32_t offset) { return hw.read(Area::power, offset); }
    void write(gpu::Area, uint32_t offset, uint32_t value) {
        if (clocks.failure == Failure::none) clocks = look_at_clocks(hw);
        if (clocks.failure == Failure::none) hw.write(Area::power, offset, value);
    }
    uint64_t now_us() { return hw.now_us(); }
    void wait_us(uint32_t n) { hw.wait_us(n); }

    // The first clock that was found stopped at a write.
    Finding clocks = nothing_wrong;

  private:
    Hardware &hw;
};

constexpr Finding translate(const gpu::Result &result) {
    Failure failure = Failure::island;
    if (result.fine)
        failure = Failure::none;
    else if (result.failure == gpu::Failure::power_switch)
        failure = Failure::power_switch;
    else if (result.failure == gpu::Failure::sram)
        failure = Failure::sram;
    return {failure, result.offset, result.value};
}

template <class Hardware> Finding look_at_island(Hardware &hw) {
    PowerView<Hardware> view(hw);
    return translate(gpu::detail::judge_island(view, island));
}

// All that has to hold before the audio block may be touched. Reads only.
template <class Hardware> Finding look_at_all(Hardware &hw) {
    Finding finding = look_at_clocks(hw);
    if (finding.failure == Failure::none) finding = look_at_island(hw);
    if (finding.failure == Failure::none) finding = look_at_bus(hw);
    return finding;
}

} // namespace detail

// May the audio block be touched now? Reads only.
template <class Hardware> bool is_on(Hardware &hw) {
    return detail::look_at_all(hw).failure == Failure::none;
}

// Island on, then bus open. Harmless while the audio block is in use.
template <class Hardware> Result switch_on(Hardware &hw) {
    using namespace detail;
    Result result{};
    result.found = hw.read(Area::power, control);
    const auto end = [&result](const Finding &finding) {
        result.fine = finding.failure == Failure::none;
        result.failure = finding.failure;
        result.offset = finding.offset;
        result.value = finding.value;
        return result;
    };

    if (const Finding clocks = look_at_clocks(hw); clocks.failure != Failure::none) return end(clocks);

    result.was_on = look_at_island(hw).failure == Failure::none;
    if (!result.was_on) {
        PowerView<Hardware> view(hw);
        gpu::detail::IslandControl<PowerView<Hardware>> steps(view);
        const Finding island_now = translate(gpu::detail::switch_on(view, steps, island, result.sram_us));
        // A stopped clock is the reason for whatever else went wrong.
        if (view.clocks.failure != Failure::none) return end(view.clocks);
        if (island_now.failure != Failure::none) return end(island_now);
        if (const Finding clocks = look_at_clocks(hw); clocks.failure != Failure::none) return end(clocks);
    }

    // The bus last: whoever comes through must find somebody to answer. After
    // switching on it is released in any case, because nothing shows that the
    // sign belongs to this protection. An island that was on is left alone
    // unless the sign says that the bus is closed.
    if (!result.was_on || look_at_bus(hw).failure != Failure::none) {
        hw.write(Area::bus, protection_release, protection_bit);
        Finding bus = nothing_wrong;
        if (!gpu::detail::wait_until(hw, protection_limit, [&] {
                bus = look_at_bus(hw);
                return bus.failure == Failure::none;
            }))
            return end(bus);
    }
    return end(look_at_all(hw));
}

} // namespace malum::mt6893_audio_island
