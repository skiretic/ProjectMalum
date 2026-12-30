// SPDX-License-Identifier: MIT
//
// Tests of mt6893_flashlink.hpp on the model: the cases of the sheet's section
// 6.1, then faults at every call, absences at every call, and random states.

#include "mt6893_flashlink_model.hpp"

#include <cstring>

using namespace malum::mt6893_flashlink;
using model::kNever;
using model::Model;
using model::Op;
using model::PhyReset;
using model::Setup;

static unsigned failures = 0, runs = 0;
static const char *current = "";
static bool stop_at_first = false; // for the planted faults

static void expect(bool ok, const char *what, const Model &m, int line) {
    if (ok) return;
    if (++failures <= 10) {
        std::printf("FAILED [%s] line %d: %s; breach '%s'\n", current, line, what, m.breach.c_str());
        for (const auto &l : m.lines)
            std::printf("    %s\n", l.c_str());
    }
    if (stop_at_first) std::exit(1);
}
#define EXPECT(condition) expect((condition), #condition, m, __LINE__)

// Runs start_fresh() and checks what must hold in every case.
static Result run(Model &m, unsigned limit = 4) {
    ++runs;
    const Result r = FlashLink<Model>(m).start_fresh(limit);
    EXPECT(m.breach.empty());
    EXPECT(m.blocks_unchanged());
    EXPECT(m.resets <= 4);
    EXPECT(r.trouble != nullptr);
    // The caller's log adds its own name.
    EXPECT(std::strncmp(r.trouble, "UFS", 3) != 0);
    for (const std::string &l : m.lines)
        EXPECT(l.rfind("UFS", 0) != 0);
    if (m.s.bad_read_at == 0) {
        if (r.up) {
            EXPECT(m.ready_for_use());
            EXPECT(r.trouble[0] == '\0' && !r.controller_stuck);
        } else {
            EXPECT(r.trouble[0] != '\0' && r.gear == 0);
            EXPECT(m.is_off() || r.controller_stuck);
        }
    }
    return r;
}

static bool says(const Result &r, const char *part) {
    return std::strstr(r.trouble, part) != nullptr;
}

static void good_start(const Setup &s) {
    Model m(s);
    const Result r = run(m);
    EXPECT(r.up && r.gear == 4 && r.next_limit == 4 && m.resets == 1);
    EXPECT(m.lines.size() == 2); // the reset, and what both ends offer
}

static Setup from_running_link() {
    Setup s;
    s.controller_on = true;
    s.device_in_reset = false;
    s.clock_on = true;
    s.phy[0] = 0x800;
    s.phy[1] = 0x8c;
    s.phy[2] = 0x160;
    s.phy[3] = 0;
    return s;
}

static void start_states() {
    current = "after an orderly Linux";
    good_start({});
    for (PhyReset reset : {PhyReset::keeps, PhyReset::clears}) {
        Setup s;
        s.phy_reset = reset;
        good_start(s);
    }
    current = "from a link that ran";
    good_start(from_running_link());

    current = "value bits and clock gating bit read 0";
    {
        Setup s;
        s.values_read_back = false;
        s.gating_reads_back = false;
        good_start(s);
    }
    current = "the resets stop the reference clock";
    {
        Setup s = from_running_link();
        s.reset_stops_clock = true;
        good_start(s);
        Model m(s);
        run(m);
        EXPECT(m.clock_calls == 2);
    }
    current = "a running clock is left alone";
    {
        Model m(from_running_link());
        run(m);
        EXPECT(m.clock_calls == 0);
    }
    current = "from the bootloader's state";
    // Every mix of named bits in each register, kept by the PHY's reset...
    for (unsigned bits = 0; bits < 1024; ++bits) {
        Setup s = from_running_link();
        s.controller_on = bits & 1;
        s.values_read_back = bits & 2;
        s.phy[0] = 0x40000001 | (bits & 15) << 8;
        s.phy[3] = 0x00000100 | (bits & 15) << 17;
        s.phy[1] = 0x8c | (bits >> 4 & 1) << 18;
        s.phy[2] = 0x160 | (bits >> 5 & 3);
        good_start(s);
    }
    // ...and random ones, left behind by it, with random delays.
    uint32_t x = 1;
    auto random = [&x] {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        return x;
    };
    for (unsigned i = 0; i < 800; ++i) {
        Setup s;
        s.controller_on = random() & 1;
        s.clock_on = random() & 1;
        s.reset_stops_clock = random() & 1;
        s.values_read_back = random() & 1;
        s.gating_reads_back = random() & 1;
        s.phy_reset = random() & 1 ? PhyReset::scrambles : PhyReset::keeps;
        s.scramble = random();
        for (uint32_t &p : s.phy)
            p = random();
        s.old_events = random() & 0x414;
        s.off_us = random() % 99'000;
        s.on_us = random() % 99'000;
        s.ready_us = random() % 99'000;
        s.clock_us = random() % 2'900;
        s.seen_us = random() % 90'000;
        s.start_us = random() % (i % 8 ? 100'000 : 2'900'000);
        s.change_us = random() % 490'000;
        good_start(s);
    }
}

static void gears_and_lanes() {
    current = "limit 0";
    {
        Model m({});
        const Result r = run(m, 0);
        EXPECT(r.up && r.gear == 0 && r.next_limit == 0 && m.speed_writes == 0 && m.resets == 1);
    }
    current = "every limit, ends, lanes and version";
    for (unsigned limit = 1; limit <= 6; ++limit)
        for (uint32_t own = 1; own <= 5; ++own)
            for (uint32_t device = 1; device <= 5; ++device)
                for (uint32_t lanes = 0; lanes < 4; ++lanes)
                    for (uint32_t version = 3; version <= 6; ++version) {
                        Setup s;
                        s.own_gear = own;
                        s.device_gear = device;
                        s.lanes_out = 1 + (lanes & 1);
                        s.lanes_in = 1 + (lanes >> 1);
                        s.version = version;
                        Model m(s);
                        const Result r = run(m, limit);
                        auto low = [](unsigned a, unsigned b) { return a < b ? a : b; };
                        const unsigned top = low(limit, 4), out = low(top, device), in = low(top, own);
                        EXPECT(r.up && m.resets == 1 && r.next_limit == top);
                        EXPECT(r.sending_gear == out && r.receiving_gear == in);
                        EXPECT(r.gear == low(out, in));
                        EXPECT(m.attributes[0x1568] == out && m.attributes[0x1583] == in);
                    }
    current = "a new end that refuses 'no training'";
    {
        Setup s;
        s.refuses_training_none = true;
        Model m(s);
        const Result r = run(m, 3);
        EXPECT(r.up && r.gear == 3 && m.resets == 1);
    }
    current = "gear 0 or no sensible lanes";
    for (int which = 0; which < 4; ++which) {
        Setup s;
        (which == 0   ? s.own_gear
         : which == 1 ? s.device_gear
         : which == 2 ? s.lanes_out
                      : s.lanes_in) = which == 3 ? 3 : 0;
        Model m(s);
        const Result r = run(m);
        EXPECT(r.up && r.gear == 0 && r.next_limit == 0 && m.changes == 0 && m.resets == 4);
    }
    current = "gear 4 refused / agreed on without an answer";
    for (int silent = 0; silent < 2; ++silent) {
        Setup s;
        (silent ? s.works_up_to : s.agrees_up_to) = 3;
        Model m(s);
        const Result r = run(m);
        EXPECT(r.up && r.gear == 2 && r.next_limit == 2 && m.resets == 2);
    }
    current = "no gear works";
    for (int how = 0; how < 3; ++how) {
        Setup s;
        if (how == 0) s.agrees_up_to = 0;
        if (how == 1) s.works_up_to = 0;
        if (how == 2) s.event_missing = true;
        Model m(s);
        const Result r = run(m);
        EXPECT(r.up && r.gear == 0 && r.next_limit == 0 && m.resets == 4 && m.changes == 3);
        EXPECT(m.lines.size() == 4 + 3 + 1);
    }
}

static void failing_parts() {
    current = "the link fails once";
    {
        Setup s;
        s.link_failures = 1;
        Model m(s);
        const Result r = run(m);
        EXPECT(r.up && r.gear == 4 && r.next_limit == 4 && m.resets == 2);
    }
    current = "the link always fails";
    {
        Setup s;
        s.link_failures = 99;
        Model m(s);
        const Result r = run(m);
        EXPECT(!r.up && says(r, "link does not start") && m.resets == 4 && m.is_off());
        EXPECT(r.next_limit == 4 && !r.controller_stuck);
        EXPECT(m.lines.size() == 8);
    }
    current = "the firmware refuses the device's reset";
    for (int level = 0; level < 2; ++level) {
        Setup s;
        s.firmware_refuses_level = level;
        Model m(s);
        const Result r = run(m);
        EXPECT(!r.up && says(r, "refused") && m.enables == 0 && m.resets == 4 && m.is_off());
    }
    current = "the reference clock never starts";
    {
        Setup s;
        s.clock_us = kNever;
        Model m(s);
        const Result r = run(m);
        EXPECT(!r.up && says(r, "reference clock") && m.enables == 0);
        EXPECT(m.told_on_before == 4 && m.told_off_after == 4);
    }
    current = "a force bit that stays";
    for (int i = 0; i < 4; ++i)
        for (uint32_t bit = 1; bit != 0; bit <<= 1) {
            if (!(model::kPhy[i].forces & bit)) continue;
            Setup s;
            s.stuck_force = i;
            s.stuck_bit = bit;
            Model m(s);
            const Result r = FlashLink<Model>(m).start_fresh(4);
            // The order of the hand-over can't be kept with a stuck bit, so
            // only the outcome counts here, not the model's breaches.
            EXPECT(!r.up && says(r, "stays forced") && m.enables == 0 && m.resets == 4);
        }
    current = "the controller doesn't stop";
    {
        Setup s = from_running_link();
        s.off_us = kNever;
        Model m(s);
        const Result r = run(m);
        EXPECT(!r.up && r.controller_stuck && says(r, "does not stop") && m.resets == 0 && m.enables == 0);
        EXPECT(m.now < 1'000'000);
    }
    current = "the controller doesn't stop after a failure";
    {
        Setup s;
        s.off_us = kNever;
        s.link_failures = 1;
        Model m(s);
        const Result r = run(m);
        EXPECT(!r.up && r.controller_stuck && says(r, "does not stop") && m.resets == 1);
    }
    current = "the controller doesn't stop after the last attempt";
    {
        // The clock fails three times (never enabled), the fourth attempt gets
        // up to the link, and then the controller stays on.
        Setup s;
        s.off_us = kNever;
        s.link_failures = 99;
        s.fail_op = Op::firmware;
        Model m(s);
        struct Late : Model {
            using Model::Model;
            uint64_t firmware(uint32_t op, uint64_t a, uint64_t b) {
                s.firmware_refuses_level = resets + (op == 2 && a == 0) < 4 ? 1 : -1;
                return Model::firmware(op, a, b);
            }
        } late(s);
        const Result r = FlashLink<Late>(late).start_fresh(4);
        expect(!r.up && r.controller_stuck && says(r, "link does not start") && late.resets == 4 &&
                   late.breach.empty(),
               "stuck at the end is marked", late, __LINE__);
    }
    current = "controller, lists or device never ready";
    for (int which = 0; which < 4; ++which) {
        Setup s;
        if (which == 0) s.on_us = kNever;
        if (which == 1) {
            s.fail_op = Op::lists;
            s.fail_at = 1;
            s.fail_forever = true;
        }
        if (which == 2) s.start_us = kNever;
        if (which == 3) s.seen_us = kNever / 2;
        Model m(s);
        const Result r = run(m);
        EXPECT(!r.up && m.resets == 4 && m.is_off() && r.next_limit == 4);
        EXPECT(m.now < 15'000'000);
        static const char *const text[] = {"controller does not start", "device does not answer",
                                           "finish its start", "no device"};
        EXPECT(says(r, text[which]));
    }
    current = "the clock stands still";
    {
        Setup s;
        s.start_us = kNever;
        s.clock_stands_still = true;
        Model m(s);
        const Result r = run(m);
        EXPECT(!r.up && m.resets == 4);
    }
}

static void surroundings() {
    current = "surroundings_ready";
    {
        Model m({});
        EXPECT(FlashLink<Model>(m).surroundings_ready());
        EXPECT(m.breach.empty() && m.resets == 0 && m.enables == 0 && m.ops == 2 && m.lines.empty());
    }
    {
        Model m(from_running_link()); // controller on: hands off
        EXPECT(!FlashLink<Model>(m).surroundings_ready());
        EXPECT(m.breach.empty() && m.calls == 2 && m.lines.size() == 1);
    }
    {
        Setup s;
        s.clock_us = kNever;
        Model m(s);
        EXPECT(!FlashLink<Model>(m).surroundings_ready());
        EXPECT(m.breach.empty() && m.told_off_after == 1);
    }
}

static void faults_everywhere() {
    current = "each operation fails at each of its calls";
    for (int op = 0; op <= static_cast<int>(Op::count); ++op)
        for (int effect = 0; effect < 2; ++effect)
            for (int forever = 0; forever < 2; ++forever)
                for (unsigned at = 1;; ++at) {
                    Setup s;
                    s.fail_op = static_cast<Op>(op);
                    s.fail_at = at;
                    s.fail_forever = forever;
                    s.fail_with_effect = effect;
                    s.start_us = 20'000;
                    Model m(s);
                    const Result r = run(m);
                    if (m.fired == 0) {
                        EXPECT(at > 1);
                        break;
                    }
                    if (!forever) EXPECT(r.up && r.gear >= 2 && m.resets == 2);
                    if (forever) EXPECT(!r.up || r.gear == 0);
                }
    current = "two operations fail";
    for (int effect = 0; effect < 2; ++effect)
        for (unsigned first = 1;; ++first) {
            bool any = false;
            for (unsigned second = first + 1;; ++second) {
                Setup s;
                s.start_us = 5'000; // few polls: they are all alike
                s.fail_at = first;
                s.fail_too = second;
                s.fail_with_effect = effect;
                Model m(s);
                const Result r = run(m);
                any |= m.fired % 1000 != 0;
                if (m.fired < 1000) break;
                EXPECT(r.up && m.resets <= 3);
            }
            if (!any) break;
        }
    current = "each register read is wrong once";
    for (uint32_t word : {0u, ~0u, 0x55555555u, 0xAAAAAAAAu})
        for (unsigned at = 1;; ++at) {
            Setup s;
            s.bad_read_at = at;
            s.bad_word = word;
            s.start_us = 20'000;
            Model m(s);
            m.s.old_events = 0;
            run(m);
            if (m.fired == 0) break;
        }
}

static void absences() {
    current = "the thread is away";
    for (uint64_t away : {1'000'000ull, 10'000'000ull})
        for (unsigned at = 1;; ++at) {
            Setup s;
            s.away_at = at;
            s.away_us = away;
            // As slow as the limits allow, so that every wait really waits.
            s.off_us = s.on_us = 90'000;
            s.controller_on = true;
            s.clock_us = 2'900;
            s.start_us = 100'000;
            s.change_us = 90'000;
            Model m(s);
            const Result r = run(m);
            EXPECT(r.up && r.gear == 4 && m.resets == 1);
            if (m.fired == 0) break;
        }
}

int main(int argc, char **) {
    stop_at_first = argc > 1;
    start_states();
    gears_and_lanes();
    failing_parts();
    surroundings();
    faults_everywhere();
    absences();
    std::printf("%s: %u runs, %u failures\n", failures ? "FAILED" : "passed", runs, failures);
    return failures ? 1 : 0;
}
