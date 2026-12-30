// SPDX-License-Identifier: MIT
//
// usage: test directed | sweep <shard> <shards>

#include <initializer_list>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "g77_reset_model.hpp"

using g77::bring_up::Failure;
using model::Clock;
using model::Gpu;
using model::MaskFate;
using model::PartSign;
using model::Plan;
using model::Rule;
using model::STAYS;
using model::When;
using model::L2;
using model::CORES;
using model::TILER;

namespace {

constexpr g77::bring_up::PowerMasks ALL{0x660067, 0x1, 0x1};
const char* const FAILURE[] = {"none", "mask_refused", "reset", "l2", "cores", "tiler", "lost_again"};

int  cases, checks, failures;
char title[200];

void note(const char* what)
{
    failures++;
    if (failures <= 20000)
        printf("FAIL %s: %s\n", title, what);
}
void check(bool good, const char* what)
{
    checks++;
    if (!good)
        note(what);
}

struct Outcome {
    g77::bring_up::Result reset{}, power{};
    uint32_t events = 0;
    uint32_t reset_delay = 0, power_delay = 0;
    uint32_t asked[3] = {}, on[3] = {};
    bool     powered = false;
};

// One or more rounds of both operations. The model's rules are judged in each.
Outcome play(const Plan& p, const g77::bring_up::PowerMasks& m = ALL, int rounds = 1)
{
    cases++;
    Gpu gpu(p, m);
    Outcome o;
    try {
        for (int i = 0; i < rounds; i++) {
            if (i)
                gpu.disturb();
            o = Outcome{};
            gpu.begin_call(false);
            o.reset = g77::bring_up::reset(gpu);
            o.reset_delay = gpu.delay_in_call();
            gpu.end_reset(o.reset);
            check(o.reset.needed_hard_reset == (gpu.hard_commands() > 0), "hard reset not told truly");
            check(o.reset.fine() || o.reset.failure == Failure::reset, "reset fails with a foreign reason");
            check(o.reset.last_offset == 0x020, "reset: last register");
            check(((o.reset.last_value & 0x100) != 0) == o.reset.fine(), "reset: last value");
            if (o.reset.fine()) {
                check(o.reset.ready_after_reset.l2 == gpu.shown_after_reset(L2) &&
                          o.reset.ready_after_reset.cores == gpu.shown_after_reset(CORES) &&
                          o.reset.ready_after_reset.tiler == gpu.shown_after_reset(TILER),
                      "ready bits after the reset not told truly");
                check(gpu.looked_at(L2) && gpu.looked_at(CORES) && gpu.looked_at(TILER),
                      "ready bits after the reset not read");
                gpu.begin_call(true);
                o.power = g77::bring_up::power_up(gpu, m);
                o.powered = true;
                o.power_delay = gpu.delay_in_call();
                gpu.end_power(o.power);
                check(o.power.failure != Failure::reset, "power_up claims a failed reset");
            }
            o.events = gpu.pending_events();
            for (int k = 0; k < 3; k++) {
                o.asked[k] = gpu.asked_for(k);
                o.on[k] = gpu.on(k);
            }
        }
    } catch (const model::Stuck&) {
    }
    for (int i = 0; i < static_cast<int>(Rule::count); i++)
        if (gpu.broken[i]) {
            char text[80];
            snprintf(text, sizeof text, "rule %s", model::rule_name(static_cast<Rule>(i)));
            note(text);
        }
    checks++;
    return o;
}

void name(const char* s) { snprintf(title, sizeof title, "%s", s); }
void fails_with(const Outcome& o, Failure f, bool hard = false)
{
    const g77::bring_up::Result& r = o.powered ? o.power : o.reset;
    checks++;
    if (r.failure != f) {
        char text[80];
        snprintf(text, sizeof text, "result %s, expected %s", FAILURE[static_cast<int>(r.failure)],
                 FAILURE[static_cast<int>(f)]);
        note(text);
    }
    check(o.reset.needed_hard_reset == hard, "hard reset or not");
}
void fine(const Outcome& o, bool hard = false) { fails_with(o, Failure::none, hard); }

bool same(const g77::bring_up::Result& a, const g77::bring_up::Result& b)
{
    return a.failure == b.failure && a.needed_hard_reset == b.needed_hard_reset &&
           a.last_offset == b.last_offset && a.last_value == b.last_value &&
           a.ready_after_reset.l2 == b.ready_after_reset.l2 &&
           a.ready_after_reset.cores == b.ready_after_reset.cores &&
           a.ready_after_reset.tiler == b.ready_after_reset.tiler;
}

void resets()
{
    Plan p;
    name("cold");
    for (MaskFate f : {MaskFate::keep, MaskFate::open, MaskFate::zero}) {
        p.masks = f;
        const Outcome o = play(p);
        fine(o);
        check(o.on[L2] == 1 && o.on[CORES] == 0x660067 && o.on[TILER] == 1, "not everything on");
        check(o.reset_delay <= 4 && o.power_delay <= 40, "slower than it has to be");
    }

    p = Plan{};
    p.on_before = p.masks_open = true;
    p.dying_events = 0x20081;
    name("job running");
    p.soft.us = 40;
    fine(play(p));
    name("job hanging");
    p.soft = {When::late, 3000};
    fine(play(p));
    name("job waiting for a translation");
    p.soft = {When::late, 200};
    p.old_events = 0x600;
    fine(play(p));

    p = Plan{};
    name("old sign and old events");
    p.old_events = 0x20781;
    p.soft = {When::early, 50};
    Outcome o = play(p);
    fine(o);
    check((o.events & 0x20181) == 0, "old events still there");
    name("old sign, the true one never comes");
    p.soft = {When::never, 0};
    p.hard = {When::never, 0};
    p.old_events = 0x100;
    fails_with(play(p), Failure::reset, true);

    for (int i = 0; i < 3; i++) {
        p = Plan{};
        snprintf(title, sizeof title, "fault during power-up, request %d", i);
        p.fault_at_request = i;
        p.old_events = 0x81;
        o = play(p);
        fine(o);
        check(o.events & 1, "the new fault is gone");
    }

    for (uint32_t us : {0u, 50u, 9900u}) {
        p = Plan{};
        snprintf(title, sizeof title, "soft reset after %u us", us);
        p.soft = {When::late, us};
        o = play(p);
        fine(o);
        check(o.reset.waits.soft_reset >= us && o.reset.waits.soft_reset <= us + us / 2 + 5,
              "time of the soft reset");
        check(o.reset.waits.hard_reset == 0, "time of a hard reset that wasn't");
    }

    for (uint32_t us : {0u, 30u, 9900u}) {
        p = Plan{};
        snprintf(title, sizeof title, "only the hard reset ends, after %u us", us);
        p.soft.when = When::never;
        p.hard = {When::late, us};
        o = play(p);
        fine(o, true);
        check(o.reset.waits.hard_reset >= us && o.reset.waits.hard_reset <= us + us / 2 + 5,
              "time of the hard reset");
    }

    p = Plan{};
    name("soft reset ends at the very limit");
    p.soft_at_very_limit = true;
    fine(play(p));
    p = Plan{};
    name("soft reset ends right after the last look");
    p.soft_after_last_look = true;
    // Masks that this reset opened unseen couldn't be closed again before the
    // hard one, as no other register may be touched: QUESTIONS.md, 2.
    p.masks = MaskFate::keep;
    p.hard.us = 30;
    fine(play(p), true);
    p.hard = {When::never, 0};
    fails_with(play(p), Failure::reset, true);

    p = Plan{};
    name("the given-up soft reset ends during the hard one");
    p.soft.when = When::never;
    p.hard = {When::early, 6000};
    fine(play(p), true);

    p = Plan{};
    name("neither reset ends");
    p.soft.when = p.hard.when = When::never;
    o = play(p);
    fails_with(o, Failure::reset, true);
    check(!o.asked[L2] && !o.asked[CORES] && !o.asked[TILER], "power asked for");
    check(o.reset_delay == 20000, "not 10 ms for each reset");
    name("neither reset ends, asked again");
    fails_with(play(p, ALL, 3), Failure::reset, true);
}

void parts()
{
    const Failure own[3] = {Failure::l2, Failure::cores, Failure::tiler};
    const uint32_t ready[3] = {0x160, 0x140, 0x150};
    for (int i = 0; i < 3; i++) {
        for (uint32_t us : {1u, 4900u}) {
            Plan p;
            snprintf(title, sizeof title, "part %d late by %u us", i, us);
            p.part[i] = {When::late, us};
            const Outcome o = play(p);
            fine(o);
            const uint64_t t = i == L2 ? o.power.waits.l2 : i == CORES ? o.power.waits.cores : o.power.waits.tiler;
            check(t >= us && t <= us + us / 2 + 5, "time of the wait");
        }
        Plan p;
        snprintf(title, sizeof title, "part %d never", i);
        p.part[i].when = When::never;
        Outcome o = play(p);
        fails_with(o, own[i]);
        check(o.power.last_offset == ready[i] && o.power.last_value == 0, "last value");
        // The L2's 5 ms include the 10 us for settling, needed or not.
        const uint32_t least = i == L2 ? 4990 : 5000;
        check(o.power_delay >= least && o.power_delay <= least + 40, "not 5 ms");
        if (i == L2)
            check(!o.asked[CORES] && !o.asked[TILER], "cores or tiler asked for without the L2");
        if (i == CORES)
            check(!o.asked[TILER], "tiler asked for without the cores");
        if (i == L2) {
            name("L2 never, after settling in full");
            p.part[CORES] = {When::early, STAYS};
            o = play(p);
            fails_with(o, Failure::l2);
            check(o.power_delay == 5000, "not 5 ms with the settling");
        }
    }
    {
        Plan p;
        name("all parts as late as they may be");
        p.part[L2] = {When::late, 4980};
        p.part[CORES] = p.part[TILER] = {When::late, 4990};
        const Outcome o = play(p);
        fine(o);
        check(o.power.waits.tiler >= 4990 && o.power.waits.tiler <= 4990 + 4990 / 2,
              "the tiler's time counts from its own request");
    }
    for (int bit = 0; bit < 23; bit++) {
        const uint32_t one = 1u << bit;
        if (!(ALL.cores & one))
            continue;
        Plan p;
        snprintf(title, sizeof title, "core bit %d late", bit);
        p.part[CORES] = {When::late, 4900, PartSign::again, one};
        fine(play(p));
        snprintf(title, sizeof title, "core bit %d never", bit);
        p.part[CORES].when = When::never;
        const Outcome o = play(p);
        fails_with(o, Failure::cores);
        check(o.power.last_value == (ALL.cores & ~one), "last value");
    }

    // Leftovers of the time before, for each part alone and for all of them.
    for (int which = 0; which < 4; which++)
        for (uint32_t us : {0u, 1u, 3u, 8u, STAYS}) {
            Plan p;
            snprintf(title, sizeof title, "ready from before, part %d, goes after %d us", which, static_cast<int>(us));
            for (int i = 0; i < 3; i++)
                if (which == i || which == 3)
                    p.part[i] = {When::early, us};
            const Outcome o = play(p);
            fine(o);
            check(o.power_delay <= 10 + 40, "settles for more than 10 us");
        }
    for (int which = 0; which < 4; which++)
        for (uint32_t us = 9; us < 60; us++) {
            Plan p;
            snprintf(title, sizeof title, "ready from before for long, part %d, goes after %u us", which, us);
            for (int i = 0; i < 3; i++)
                if (which == i || which == 3)
                    p.part[i] = {When::early, us};
            const Outcome o = play(p);
            check(o.power.fine() || o.power.failure == Failure::lost_again, "neither fine nor lost again");
        }

    // A part that goes between two looks, at each possible moment of the end.
    int lost = 0;
    for (uint32_t late = 1; late < 40; late++)
        for (uint32_t us = 10; us < 60; us++) {
            Plan p;
            snprintf(title, sizeof title, "cores go after %u us, tiler comes after %u", us, late);
            p.part[CORES] = {When::early, us};
            p.part[TILER] = {When::late, late};
            const Outcome o = play(p);
            check(o.power.fine() || o.power.failure == Failure::lost_again, "neither fine nor lost again");
            lost += o.power.failure == Failure::lost_again;
        }
    name("lost again");
    check(lost > 0, "never happened, so the last look isn't tested");
}

// A GPU that shows a part as ready once and no more, for the last look alone.
struct Blink {
    uint32_t part;
    int      shows = 0, settled = 0;
    uint32_t read(uint32_t at)
    {
        if (at == 0x200 || at == 0x210 || at == 0x220)
            return 0;
        if (!settled)
            return 0;
        if (at == 0x150)
            all_came = true;
        const bool gone = at == part && all_came && ++shows > (part == 0x150 ? 1 : 0);
        return gone ? 0 : 0x660067;
    }
    void write(uint32_t at, uint32_t) { settled |= at == 0x1A0; }
    void delay_us(uint32_t) {}
    uint64_t now_us() { return 0; }
    bool all_came = false;
};

void rest()
{
    for (uint32_t part : {0x160u, 0x140u, 0x150u}) {
        cases++;
        snprintf(title, sizeof title, "register %x lost before the last look", part);
        Blink b{part};
        const g77::bring_up::Result r = g77::bring_up::power_up(b, ALL);
        check(r.failure == Failure::lost_again, "not seen");
        check(r.last_offset == part, "last register");
    }

    for (int empty = 1; empty < 8; empty++) {
        snprintf(title, sizeof title, "empty masks %d", empty);
        g77::bring_up::PowerMasks m = ALL;
        if (empty & 1) m.l2 = 0;
        if (empty & 2) m.cores = 0;
        if (empty & 4) m.tiler = 0;
        fails_with(play(Plan{}, m), Failure::mask_refused);
    }

    name("fewer cores");
    const Outcome few = play(Plan{}, {0x60003, 1, 1});
    fine(few);
    check(few.on[CORES] == 0x60003 && few.asked[CORES] == 0x60003, "others asked for");
    name("fewer cores, all on from before");
    Plan extra;
    extra.part[CORES] = {When::early, STAYS};
    const Outcome kept = play(extra, {0x60003, 1, 1});
    fine(kept);
    check(kept.asked[CORES] == 0x60003, "others asked for");

    // The clock changes nothing but the reported times.
    for (int i = 0; i < 8; i++) {
        Plan p;
        if (i == 1) p.soft = {When::late, 9900};
        if (i == 2) p.soft.when = When::never;
        if (i == 3) p.soft.when = p.hard.when = When::never;
        if (i >= 4 && i < 7) p.part[i - 4].when = When::never;
        if (i == 7) p.part[CORES] = {When::late, 4900};
        snprintf(title, sizeof title, "clock, case %d", i);
        const Outcome real = play(p);
        for (Clock c : {Clock::zero, Clock::jumping, Clock::backwards}) {
            p.clock = c;
            const Outcome o = play(p);
            check(same(o.reset, real.reset) && same(o.power, real.power), "the clock changes the result");
        }
    }

    for (int i = 0; i < 4; i++) {
        Plan p;
        if (i == 1) p.soft.when = When::never;
        if (i == 2) p.part[TILER].when = When::never;
        if (i == 3) p.part[L2] = {When::early, 1};
        snprintf(title, sizeof title, "again and again, case %d", i);
        const Outcome once = play(p);
        for (int rounds : {2, 10}) {
            const Outcome o = play(p, ALL, rounds);
            check(o.reset.failure == once.reset.failure && o.power.failure == once.power.failure &&
                      o.reset.needed_hard_reset == once.reset.needed_hard_reset,
                  "not the same result");
        }
    }
}

// Every choice of every sign with every choice of the others.
void sweep(int shard, int shards)
{
    enum Kind { good, bad, murky };
    struct Part { PartSign sign; Kind kind; };
    const Part PART[] = {
        {{When::prompt, 0}, good},
        {{When::late, 1}, good},
        {{When::late, 4900}, good},
        {{When::never, 0}, bad},
        {{When::early, 1}, good},
        {{When::early, 6}, good},
        {{When::early, STAYS}, good},
        {{When::early, 25}, murky},
        {{When::early, 1, PartSign::not_again}, bad},
        {{When::early, 25, PartSign::swallowed}, murky},
    };
    struct Resets { model::ResetSign soft, hard; int end; };  // 0 soft, 1 hard, 2 neither
    const Resets RESET[] = {
        {{When::late, 0}, {}, 0},
        {{When::late, 50}, {}, 0},
        {{When::late, 9900}, {}, 0},
        {{When::early, 50}, {}, 0},
        {{When::never, 0}, {When::late, 30}, 1},
        {{When::never, 0}, {When::late, 9900}, 1},
        {{When::never, 0}, {When::early, 6000}, 1},
        {{When::never, 0}, {When::never, 0}, 2},
    };
    constexpr int parts_n = 10, resets_n = 8;
    int n = 0;
    for (int s = 0; s < resets_n; s++)
        for (int a = 0; a < parts_n; a++)
            for (int b = 0; b < parts_n; b++)
                for (int c = 0; c < parts_n; c++) {
                    if (n++ % shards != shard)
                        continue;
                    Plan p;
                    p.soft = RESET[s].soft;
                    p.hard = RESET[s].hard;
                    p.part[L2] = PART[a].sign;
                    p.part[CORES] = PART[b].sign;
                    p.part[TILER] = PART[c].sign;
                    const int mix = n / shards;
                    p.masks = static_cast<MaskFate>(mix % 3);
                    p.clock = static_cast<Clock>(mix / 3 % 4);
                    p.old_events = mix & 1 ? 0x20681 : 0;
                    p.dying_events = mix & 2 ? 0x20081 : 0;
                    p.masks_open = mix & 4;
                    snprintf(title, sizeof title, "sweep: resets %d, L2 %d, cores %d, tiler %d", s, a, b, c);
                    const Outcome o = play(p);
                    if (RESET[s].end == 2) {
                        fails_with(o, Failure::reset, true);
                        continue;
                    }
                    const Kind k[3] = {PART[a].kind, PART[b].kind, PART[c].kind};
                    const Failure own[3] = {Failure::l2, Failure::cores, Failure::tiler};
                    Failure expected = Failure::none;
                    bool any_murky = false;
                    for (int i = 2; i >= 0; i--) {
                        if (k[i] == bad)
                            expected = own[i];
                        any_murky |= k[i] == murky;
                    }
                    if (!any_murky) {
                        fails_with(o, expected, RESET[s].end == 1);
                    } else {
                        check(expected == Failure::none || !o.power.fine(), "fine although a part never comes");
                        const bool swallowed = a == 9 || b == 9 || c == 9;
                        check(expected != Failure::none || swallowed || o.power.fine() ||
                                  o.power.failure == Failure::lost_again,
                              "neither fine nor lost again");
                    }
                }
}

}  // namespace

int main(int argc, char** argv)
{
    if (argc == 2 && !strcmp(argv[1], "directed")) {
        resets();
        parts();
        rest();
    } else if (argc == 4 && !strcmp(argv[1], "sweep")) {
        sweep(atoi(argv[2]), atoi(argv[3]));
    } else {
        return 2;
    }
    printf("%s: %d cases, %d checks, %d failures\n", argv[1], cases, checks, failures);
    return failures ? 1 : 0;
}
