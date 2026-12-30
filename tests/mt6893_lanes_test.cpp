// SPDX-License-Identifier: MIT
//
// Test of the choice of the link's phases (audio-microphone-SPEC.md, section 5)
// against a slow and obvious check. Argument "k/n": share of the random inputs.
#include "mt6893_microphone.hpp"
#include "mt6359_check.hpp"

#include <algorithm>

using namespace malum::mt6893_lanes;

namespace {

// A lane whose number goes up by one from each given step on.
constexpr Lane picture(int a, int b = 99, int c = 99, uint8_t base = 3) {
    Lane lane{};
    for (int i = 0; i < steps; ++i)
        lane.number[i] = static_cast<uint8_t>(base + (i >= a) + (i >= b) + (i >= c));
    return lane;
}

// The room in the words of section 5: the nearest of all steps that differ.
int slow_room(const Lane &lane, int step) {
    if (lane.number[step] > 15) return 0;
    int nearest = 1000;
    for (int other = -1; other <= 43; ++other) {
        const bool outside = other < 0 || other > 42;
        if (outside || lane.number[other] != lane.number[step])
            nearest = std::min(nearest, std::abs(other - step));
    }
    return nearest;
}

void compare(const Lane &l0, const Lane &l1) {
    const Choice c = choose(l0, l1);
    int room0[43], room1[43];
    uint32_t seen0 = 0, seen1 = 0;
    for (int i = 0; i < 43; ++i) {
        room0[i] = slow_room(l0, i);
        room1[i] = slow_room(l1, i);
        if (l0.number[i] <= 15) seen0 |= 1u << l0.number[i];
        if (l1.number[i] <= 15) seen1 |= 1u << l1.number[i];
    }
    int best_equal = 0, best_any = 0;
    for (int i = 0; i < 43; ++i)
        for (int j = 0; j < 43; ++j) {
            const int both = std::min(room0[i], room1[j]);
            best_any = std::max(best_any, both);
            if (l0.number[i] == l1.number[j]) best_equal = std::max(best_equal, both);
        }
    const bool change = (seen0 & (seen0 - 1)) && (seen1 & (seen1 - 1));
    const int want = best_equal < 3 ? best_any : best_equal;
    REQUIRE(c.phase0 <= 42 && c.phase1 <= 42, "phase above 42", "%d %d", c.phase0, c.phase1);
    REQUIRE(c.measured == (change && want >= 2), "measured or not", "room %d", want);
    REQUIRE(c.number0 == l0.number[c.phase0] && c.number1 == l1.number[c.phase1], "numbers", "%d %d",
            c.number0, c.number1);
    if (!c.measured) {
        REQUIRE(c.phase0 == 0 && c.phase1 == 0 && c.alignment == 0 && c.room == 0, "not measured: phases 0",
                "%d %d", c.phase0, c.phase1);
        return;
    }
    REQUIRE(c.number0 <= 15 && c.number1 <= 15, "no answer taken as a number", "%d %d", c.number0, c.number1);
    REQUIRE(c.room == want && std::min(room0[c.phase0], room1[c.phase1]) == want, "not the largest room",
            "%d, best %d", c.room, want);
    if (best_equal == want)
        REQUIRE(c.number0 == c.number1, "equal numbers first", "%d %d", c.number0, c.number1);
    const int a = c.number0, b = c.number1;
    REQUIRE(c.alignment == (std::abs(a - b) << 12 | (a >= b ? 0 : 0x100)), "alignment", "0x%04X",
            c.alignment);
}

// Constant expressions, and the pictures that were measured.
constexpr Choice measured_picture = choose(picture(1), picture(2));
AT_COMPILE_TIME(measured_picture.measured &&measured_picture.number0 == 4 && measured_picture.number1 == 4);
AT_COMPILE_TIME(measured_picture.room >= 20 && measured_picture.room <= 22 &&
                measured_picture.alignment == 0);
AT_COMPILE_TIME(!choose(picture(99), picture(1)).measured);
AT_COMPILE_TIME(!choose(picture(1), picture(99)).measured);
constexpr Lane plain_lane = picture(1);
AT_COMPILE_TIME(noexcept(choose(plain_lane, plain_lane)));
AT_COMPILE_TIME(fixed_phases.phase0 == 0 && fixed_phases.phase1 == 0);
constexpr Picture both_alike = {picture(1), picture(2)};
AT_COMPILE_TIME(decide(both_alike, both_alike, true).phase0 == 0);

} // namespace

int main(int argc, char **argv) {
    unsigned part = 0, parts = 1;
    if (argc > 1 && std::sscanf(argv[1], "%u/%u", &part, &parts) != 2) return 2;
    if (part == 0) {
        current_case = "one change at each step";
        for (int a = 0; a <= 43; ++a)
            for (int b = 0; b <= 43; ++b)
                for (uint8_t base : {uint8_t{3}, uint8_t{4}, uint8_t{9}})
                    compare(picture(a), picture(b, 99, 99, base));
        current_case = "the same input, the same answer";
        const Choice x = choose(picture(1), picture(1)), y = choose(picture(1), picture(1));
        REQUIRE(x.phase0 == y.phase0 && x.phase1 == y.phase1 && x.phase0 == x.phase1, "same answer", "%d %d",
                x.phase0, x.phase1);
        current_case = "holes at each place";
        for (int hole = 0; hole < 43; ++hole)
            for (int length = 1; length <= 43 - hole; ++length)
                for (int a = 0; a < 43; a += 3) {
                    Lane l0 = picture(a), l1 = picture(7);
                    for (int i = 0; i < length; ++i)
                        l0.number[hole + i] = no_answer;
                    compare(l0, l1);
                    compare(l1, l0);
                    compare(l0, l0);
                }
        current_case = "fixed phases";
        const Picture usual = {picture(1), picture(2)}, moved = {picture(12), picture(14)};
        Choice f = take_fixed(usual, fixed_phases);
        REQUIRE(f.measured && f.phase0 == 0 && f.phase1 == 0 && f.number0 == 3 && f.number1 == 3 &&
                    f.alignment == 0,
                "fixed", " ");
        REQUIRE(!take_fixed({picture(1), picture(2, 99, 99, 4)}, fixed_phases).measured,
                "different numbers at step 0", " ");
        Picture hole = usual;
        hole.lane1.number[0] = no_answer;
        REQUIRE(!take_fixed(hole, fixed_phases).measured, "no answer at step 0", " ");
        hole.lane0.number[0] = no_answer;
        REQUIRE(!take_fixed(hole, fixed_phases).measured, "no answer at step 0", " ");
        current_case = "fixed phases or the choice";
        REQUIRE(decide(usual, usual, true).phase0 == 0,
                "choice used though the meter doesn't see the inversion", " ");
        REQUIRE(decide(usual, moved, false).phase0 == 0, "fixed phases by default", " ");
        f = decide(usual, moved, true);
        REQUIRE(f.measured && f.phase0 == choose(moved.lane0, moved.lane1).phase0 &&
                    f.phase1 == choose(moved.lane0, moved.lane1).phase1,
                "choice from the first picture", "%d %d", f.phase0, f.phase1);
        for (int lane = 0; lane < 2; ++lane)
            for (int i = 0; i < steps; ++i) {
                Picture other = usual;
                (lane ? other.lane1 : other.lane0).number[i] = i % 2 ? no_answer : uint8_t{9};
                REQUIRE(differ(usual, other) && differ(other, usual) && !differ(other, other),
                        "difference not seen", "lane %d step %d", lane, i);
            }
    }
    current_case = "two and three changes, random";
    Random random(99 + part);
    for (uint32_t i = 0; i < 1000000 / parts; ++i) {
        Lane lane[2];
        for (Lane &l : lane) {
            const uint32_t style = random.below(8);
            int number = static_cast<int>(random.below(16));
            for (int s = 0; s < 43; ++s) {
                if (style == 0)
                    number = static_cast<int>(random.below(256));
                else if (random.below(4 + style * 6) == 0)
                    number =
                        random.below(5) == 0 ? 255 : static_cast<int>(random.below(style < 4 ? 16 : 3) + 2);
                l.number[s] = static_cast<uint8_t>(number > 15 ? 255 : number);
            }
        }
        compare(lane[0], lane[1]);
    }
    std::printf("lanes: all cases pass (%u/%u)\n", part + 1, parts);
}
