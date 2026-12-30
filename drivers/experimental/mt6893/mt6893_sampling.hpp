// SPDX-License-Identifier: MIT
//
// Hardware facts from Linux (GPL-2.0): drivers/mmc/host/mtk-sd.c, that there are 32 steps; the rest is measured on the
// device. Written from a fact sheet alone, without the old code or the Linux driver at hand. No code taken.
//
// Chooses the sampling delay of the MT6893 microSD controller from the result
// of a sweep over all 32 steps. Meant for SDR104; the slower modes need no rule.

#pragma once

#include <stdint.h>

namespace malum::mt6893_sampling {

inline constexpr uint8_t kSteps = 32;

// Leaves at least three good steps on each side of the chosen one. The edges
// were seen to move by one step between two starts.
inline constexpr uint8_t kLeastRoom = 8;

struct Choice {
    bool usable = false;
    uint8_t step = 0; // means something only if `room` is not 0
    uint8_t room = 0; // length of the unbroken range around `step`, 0 to 32
};

// Bit n of `worked` is 1 if step n worked.
//
// The step farthest from everything not known to work is the middle of the
// longest range. Comparing lengths, not distances, matters: the middles of 7
// and of 8 steps are equally far from the edges, but only 8 are enough.
// Among equally long ranges the first wins, and of two middles the lower one.
constexpr Choice choose(uint32_t worked) noexcept {
    uint8_t best_first = 0;
    uint8_t best_length = 0;
    uint8_t length = 0; // of the range that ends at the current step
    for (uint8_t step = 0; step < kSteps; ++step) {
        const bool good = ((worked >> step) & 1u) != 0;
        length = good ? static_cast<uint8_t>(length + 1) : uint8_t{0};
        if (length > best_length) {
            best_length = length;
            best_first = static_cast<uint8_t>(step + 1 - length);
        }
    }
    if (best_length == 0) {
        return {};
    }
    return {best_length >= kLeastRoom, static_cast<uint8_t>(best_first + (best_length - 1) / 2), best_length};
}

} // namespace malum::mt6893_sampling
