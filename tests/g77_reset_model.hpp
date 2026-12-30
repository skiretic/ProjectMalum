// SPDX-License-Identifier: MIT
//
// A Mali-G77 as far as reset and power go, written from the sheet alone. It is
// as unkind as the sheet allows, and it notes every rule that is broken.

#ifndef G77_TEST_MODEL_HPP
#define G77_TEST_MODEL_HPP

#include <stdint.h>

#include "g77_reset.hpp"

namespace model {

#define G77_RULES(X)                                                          \
    X(unknown_register)      /* section 2 lacks it, or not in this direction */ \
    X(unknown_event)         /* an event cleared that section 2 lacks */       \
    X(unknown_command)                                                         \
    X(command_repeated)      /* more than one of each kind in one call */      \
    X(masks_open_at_reset)                                                     \
    X(old_sign_not_cleared)                                                    \
    X(touched_during_reset)  /* anything but 0x020 and 0x024 */                \
    X(sign_not_seen)         /* reset over, but nobody looked */               \
    X(hard_without_soft)                                                       \
    X(hard_too_early)        /* the soft one hadn't had its full time */       \
    X(hard_without_last_look)                                                  \
    X(mask_opened)                                                             \
    X(masks_open_at_end)                                                       \
    X(setting_wrong)                                                           \
    X(setting_missing)       /* at the end: 0xF00, or any other */             \
    X(l2_before_coherency)                                                     \
    X(units_before_l2)                                                         \
    X(tiler_before_cores)    /* not all of them ready yet */                   \
    X(cores_before_varyings)                                                   \
    X(old_events_at_power)   /* first request with the old events uncleared */ \
    X(late_event_clear)      /* cleared once power has been asked for */       \
    X(old_events_at_end)                                                       \
    X(new_fault_lost)                                                          \
    X(power_outside_mask)                                                      \
    X(no_last_look)                                                            \
    X(fine_but_off)                                                            \
    X(write_after_failure)                                                     \
    X(access_when_refused)                                                     \
    X(bad_step)              /* a delay that isn't 1 to 5 us */                \
    X(too_long)              /* waits longer than the limits allow */          \
    X(endless)

enum class Rule {
#define X(name) name,
    G77_RULES(X)
#undef X
    count
};
inline const char* rule_name(Rule r)
{
    static const char* const names[] = {
#define X(name) #name,
        G77_RULES(X)
#undef X
    };
    return names[static_cast<int>(r)];
}

inline constexpr uint64_t NEVER = ~uint64_t{0};
inline constexpr uint32_t STAYS = ~uint32_t{0};

enum class When { prompt, late, never, early };

// How a sign of power behaves. "early": the bits show ready from before the
// reset and go away `us` after its sign (STAYS: they don't go).
struct PartSign {
    When     when = When::prompt;
    uint32_t us = 0;
    enum Back { again, not_again, swallowed } back = again;  // for "early"
    uint32_t odd = 0;  // if not 0, only these bits behave so, the rest is prompt
};
struct ResetSign {
    When     when = When::prompt;
    uint32_t us = 0;
};
enum class MaskFate { keep, open, zero };
enum class Clock { real, zero, jumping, backwards };
enum { L2, CORES, TILER };

struct Plan {
    ResetSign soft;           // early: an old sign is there; the true one comes after `us`
    ResetSign hard;           // early: the soft one ends 3 ms into the hard one, which takes `us`
    PartSign  part[3];
    bool      on_before = false;       // all on, goes off with the reset's command
    uint32_t  old_events = 0;
    uint32_t  dying_events = 0;        // a dying job sets them just before the reset ends
    int       fault_at_request = -1;   // a part whose request raises fault 0
    bool      soft_at_very_limit = false;     // only the look after the limit can see it
    bool      soft_after_last_look = false;   // ends between that look and the next access
    bool      masks_open = false;
    MaskFate  masks = MaskFate::open;
    Clock     clock = Clock::real;
};

struct Stuck {};  // thrown when the code would spin for ever

class Gpu {
public:
    static constexpr uint32_t exists[3] = {0x1, 0x660067, 0x1};

    Gpu(const Plan& p, const g77::bring_up::PowerMasks& m) : plan(p), wanted{m.l2, m.cores, m.tiler}
    {
        events = p.old_events | (p.soft.when == When::early ? 0x100u : 0u);
        if (p.masks_open)
            irq[0] = irq[1] = irq[2] = ~0u;
        for (int i = 0; i < 3; i++) {
            const uint32_t odd = p.part[i].odd ? p.part[i].odd : exists[i];
            group[i][0].bits = odd & exists[i];
            group[i][0].sign = p.part[i];
            group[i][1].bits = exists[i] & ~odd;
            for (Group& g : group[i])
                if (p.on_before || g.sign.when == When::early)
                    g.on = g.bits;
        }
    }

    // ---- what the code under test uses
    uint32_t read(uint32_t at)
    {
        access();
        const uint32_t v = value(at);
        last_read[at < 0x400 ? at / 4 : 0] = seq;
        if (at == 0x020) {
            if ((v & 0x100) && !resetting())
                seen = true;
            const bool full = delayed - soft_sent_at >= 10000;
            last_look_clear = full && !(v & 0x100);
            cleared_after_look = false;
            if (last_look_clear && plan.soft_after_last_look && softs && soft_end == NEVER && !hards)
                soft_end = now + 1;
        }
        return v;
    }
    void write(uint32_t at, uint32_t v)
    {
        access();
        apply(at, v);
        const bool closes_mask = (at == 0x028 || at == 0x1008 || at == 0x2008) && v == 0;
        if (!closes_mask)
            last_write = seq;
    }
    void delay_us(uint32_t n)
    {
        if (n < 1 || n > 5)
            broke(Rule::bad_step);
        delayed += n;
        call_delay += n;
        if (plan.soft_at_very_limit && softs && soft_end == NEVER && !hards &&
            delayed - soft_sent_at >= 10000)
            soft_end = now;
        pass(uint64_t{n} * 1000);
    }
    uint64_t now_us()
    {
        // Not an access to the GPU, but a loop around it alone must end too.
        if (++clock_calls > 2000000)
            stuck();
        switch (plan.clock) {
        case Clock::zero:      return 0;
        case Clock::jumping:   return clock_calls * 100000;
        case Clock::backwards: return 1000000000 - clock_calls * 100000;
        case Clock::real:      break;
        }
        return now / 1000;
    }

    // ---- what the test uses
    void begin_call(bool power)
    {
        in_power_call = power;
        softs = hards = 0;
        call_delay = 0;
        call_accesses = 0;
        clock_calls = 0;
        call_start = seq;
    }
    void end_reset(const g77::bring_up::Result& r)
    {
        if (call_delay > 20000)
            broke(Rule::too_long);
        if (!r.fine())
            return;
        if (resetting())
            broke(Rule::touched_during_reset);
        if (irq[0] | irq[1] | irq[2])
            broke(Rule::masks_open_at_end);
    }
    void end_power(const g77::bring_up::Result& r)
    {
        if (call_delay > 15000)
            broke(Rule::too_long);
        if (r.failure == g77::bring_up::Failure::mask_refused) {
            if (seq != call_start)
                broke(Rule::access_when_refused);
            return;
        }
        if (irq[0] | irq[1] | irq[2])
            broke(Rule::masks_open_at_end);
        if (plan.fault_at_request >= 0 && fault_raised && !(events & 1))
            broke(Rule::new_fault_lost);
        if (!r.fine()) {
            if (last_write > last_read[r.last_offset / 4])
                broke(Rule::write_after_failure);
            return;
        }
        if (!set_coherency || !set_groups || !set_varyings)
            broke(Rule::setting_missing);
        const uint32_t new_ones = fault_raised ? 1u : 0u;
        if (events & 0x20181 & ~new_ones)
            broke(Rule::old_events_at_end);
        uint64_t last_came = 0;
        for (uint64_t c : came)
            last_came = c > last_came ? c : last_came;
        for (int i = 0; i < 3; i++) {
            if (!came[i] || full_look[i] <= last_came)
                broke(Rule::no_last_look);
            // What goes away after the very last look can't be known by anybody.
            if ((on(i) & wanted[i]) != wanted[i] && !(came[i] && gone[i] >= full_look[i]))
                broke(Rule::fine_but_off);
        }
    }

    uint32_t on(int part) const { return group[part][0].on | group[part][1].on; }
    uint32_t pending_events() const { return events; }
    uint64_t accesses() const { return seq; }
    uint32_t delay_in_call() const { return call_delay; }
    int      hard_commands() const { return hards; }
    uint32_t asked_for(int part) const { return asked[part]; }
    bool     looked_at(int part) const { return shown[part]; }
    uint32_t shown_after_reset(int part) const { return first_shown[part]; }
    // Something from outside opens the masks and leaves events, between two rounds.
    void     disturb() { irq[0] = irq[1] = irq[2] = ~0u; events |= 0x20781; }

    int      broken[static_cast<int>(Rule::count)] = {};
    int      broken_total = 0;

private:
    struct Group {
        uint32_t bits = 0, on = 0, coming = 0;
        uint64_t on_at = NEVER, off_at = NEVER;
        PartSign sign;
    };

    void broke(Rule r) { broken[static_cast<int>(r)]++; broken_total++; }
    [[noreturn]] void stuck() { broke(Rule::endless); throw Stuck{}; }
    bool resetting() const { return in_reset; }

    void access()
    {
        seq++;
        if (++call_accesses > 200000)
            stuck();
        pass(100);
    }

    // Lets time pass, one event after the other in the order of their times.
    void pass(uint64_t ns)
    {
        const uint64_t until = now + ns;
        for (;;) {
            uint64_t next = soft_end < hard_end ? soft_end : hard_end;
            for (auto& part : group)
                for (Group& g : part) {
                    next = g.on_at < next ? g.on_at : next;
                    next = g.off_at < next ? g.off_at : next;
                }
            if (next > until)
                break;
            now = next > now ? next : now;
            happen(next);
        }
        now = until;
    }
    void happen(uint64_t t)
    {
        if (soft_end == t) {
            soft_end = NEVER;
            events |= plan.dying_events | 0x100;
            // A hard reset under way goes on; the sign is there all the same.
            if (hard_end == NEVER && !(hards && plan.hard.when == When::never))
                reset_over();
        }
        if (hard_end == t) {
            hard_end = NEVER;
            events |= plan.dying_events | 0x100;
            reset_over();
        }
        for (int i = 0; i < 3; i++)
            for (Group& g : group[i]) {
                if (g.off_at == t) {
                    g.off_at = NEVER;
                    g.on = 0;
                    gone[i] = seq;
                    if (g.coming)
                        g.on_at = g.sign.back == PartSign::again ? t + 12000 : NEVER;
                    if (i == L2)
                        starve();
                }
                if (g.on_at == t) {
                    g.on_at = NEVER;
                    g.on |= g.coming;
                    g.coming = 0;
                    events |= 0x600;
                }
            }
    }
    void starve()  // without the L2, cores and tiler are off and forget requests
    {
        for (int i = CORES; i <= TILER; i++)
            for (Group& g : group[i]) {
                g.on = g.coming = 0;
                g.on_at = g.off_at = NEVER;
                gone[i] = seq;
            }
    }
    void reset_over()
    {
        in_reset = false;
        set_coherency = set_groups = set_varyings = false;
        if (plan.masks == MaskFate::open)
            irq[0] = irq[1] = irq[2] = ~0u;
        if (plan.masks == MaskFate::zero)
            irq[0] = irq[1] = irq[2] = 0;
        for (auto& part : group)
            for (Group& g : part)
                if (g.on && g.sign.when == When::early && g.sign.us != STAYS)
                    g.off_at = now + uint64_t{g.sign.us} * 1000;
    }

    void send_reset(uint32_t kind)
    {
        if (irq[0] | irq[1] | irq[2])
            broke(Rule::masks_open_at_reset);
        if (!sign_cleared || (events & 0x100))
            broke(Rule::old_sign_not_cleared);
        if (kind == 1) {
            if (softs++)
                broke(Rule::command_repeated);
            soft_sent_at = delayed;
            soft_end = plan.soft.when == When::never || plan.soft_at_very_limit ||
                               plan.soft_after_last_look
                           ? NEVER
                           : now + uint64_t{plan.soft.us} * 1000;
        } else {
            if (hards++)
                broke(Rule::command_repeated);
            if (!softs)
                broke(Rule::hard_without_soft);
            else if (delayed - soft_sent_at < 10000)
                broke(Rule::hard_too_early);
            if (!last_look_clear || !cleared_after_look)
                broke(Rule::hard_without_last_look);
            soft_end = plan.hard.when == When::early ? now + 3000000 : NEVER;
            hard_end = plan.hard.when == When::never ? NEVER : now + uint64_t{plan.hard.us} * 1000;
        }
        in_reset = true;
        seen = sign_cleared = events_cleared = power_asked = false;
        last_look_clear = cleared_after_look = false;
        for (int i = 0; i < 3; i++) {
            asked[i] = 0;
            came[i] = full_look[i] = 0;
            shown[i] = false;
            for (Group& g : group[i]) {
                g.coming = 0;
                g.on_at = g.off_at = NEVER;
                if (g.sign.when != When::early)
                    g.on = 0;
            }
        }
    }

    void ask(int i, uint32_t v)
    {
        if (v == 0 || (v & ~wanted[i]))
            broke(Rule::power_outside_mask);
        if (!events_cleared)
            broke(Rule::old_events_at_power);
        power_asked = true;
        asked[i] |= v;
        if (i == L2 && !set_coherency)
            broke(Rule::l2_before_coherency);
        if (i == CORES && !set_varyings)
            broke(Rule::cores_before_varyings);
        if (i == TILER && !came[CORES])
            broke(Rule::tiler_before_cores);
        if (plan.fault_at_request == i) {
            events |= 1;
            fault_raised = true;
        }
        if (i != L2) {
            if (!came[L2])
                broke(Rule::units_before_l2);
            if ((on(L2) & wanted[L2]) != wanted[L2])
                return;  // no L2, no power: the request is lost
        }
        for (Group& g : group[i]) {
            const uint32_t more = v & g.bits;
            if (!more)
                continue;
            if (g.on) {              // on already; matters only if it is about to go
                if (g.off_at != NEVER && g.sign.back == PartSign::again)
                    g.coming |= more;
                continue;
            }
            if (g.sign.when == When::never ||
                (g.sign.when == When::early && g.sign.back == PartSign::not_again))
                continue;
            g.coming |= more;
            g.on_at = now + (g.sign.when == When::late ? uint64_t{g.sign.us} * 1000 : 12000);
        }
    }

    // Registers other than 0x020 and 0x024: is this a moment to touch them?
    void judge_moment(uint32_t at, bool closing_mask)
    {
        if (at == 0x020 || at == 0x024)
            return;
        // The command has rules of its own, in send_reset.
        if (at == 0x030)
            return;
        // A new call after a failed reset has to close the masks once more.
        if (closing_mask && !softs)
            return;
        if (resetting())
            broke(Rule::touched_during_reset);
        else if (ever_reset && !seen)
            broke(Rule::sign_not_seen);
    }

    uint32_t value(uint32_t at)
    {
        judge_moment(at, false);
        switch (at) {
        case 0x020: return events;
        case 0x028: return irq[0];
        case 0x1008: return irq[1];
        case 0x2008: return irq[2];
        case 0x034: return 0;
        case 0x140: return look(CORES);
        case 0x150: return look(TILER);
        case 0x160: return look(L2);
        case 0x200: return moving(CORES);
        case 0x210: return moving(TILER);
        case 0x220: return moving(L2);
        }
        broke(Rule::unknown_register);  // settings too: reading them back isn't known to work
        return 0xDEADBEEF;
    }
    uint32_t look(int i)
    {
        const uint32_t v = on(i);
        if (!shown[i]) {
            shown[i] = true;
            first_shown[i] = v;
        }
        if (asked[i]) {
            if ((v & wanted[i]) == wanted[i]) {
                full_look[i] = seq;
                if (!came[i])
                    came[i] = seq;
            } else {
                came[i] = 0;
            }
        }
        return v;
    }
    uint32_t moving(int i) const
    {
        uint32_t v = 0;
        for (const Group& g : group[i])
            v |= g.coming | (g.off_at != NEVER ? g.on : 0);
        return v;
    }

    void set(bool& done, uint32_t v, uint32_t right)
    {
        if (v != right)
            broke(Rule::setting_wrong);
        done = true;
    }
    void apply(uint32_t at, uint32_t v)
    {
        judge_moment(at, (at == 0x028 || at == 0x1008 || at == 0x2008) && v == 0);
        switch (at) {
        case 0x024:
            if (v & ~0x20781u)
                broke(Rule::unknown_event);
            if (power_asked && in_power_call)
                broke(Rule::late_event_clear);
            events &= ~v;
            if (v & 0x100) {
                sign_cleared = true;
                cleared_after_look = true;
            }
            if (!in_reset && (v & 0x20181) == 0x20181)
                events_cleared = true;
            return;
        case 0x030:
            if (v != 1 && v != 2) {
                broke(Rule::unknown_command);
                return;
            }
            ever_reset = true;
            send_reset(v);
            return;
        case 0x028: case 0x1008: case 0x2008:
            if (v)
                broke(Rule::mask_opened);
            irq[at == 0x028 ? 0 : at == 0x1008 ? 1 : 2] = v;
            return;
        case 0x180: ask(CORES, v); return;
        case 0x190: ask(TILER, v); return;
        case 0x1A0: ask(L2, v); return;
        case 0x304: set(set_coherency, v, 31); return;
        case 0xF00: set(set_groups, v, 0xF0000); return;
        case 0xF04: set(set_varyings, v, 0x20000000); return;
        }
        broke(Rule::unknown_register);
    }

    Plan     plan;
    uint32_t wanted[3];
    Group    group[3][2];
    uint32_t events = 0, irq[3] = {};
    uint64_t now = 1000000, soft_end = NEVER, hard_end = NEVER;
    uint64_t seq = 0, call_start = 0, call_accesses = 0, clock_calls = 0, last_write = 0;
    uint64_t last_read[0x100] = {};
    uint64_t delayed = 0, soft_sent_at = 0;
    uint32_t call_delay = 0;
    int      softs = 0, hards = 0;
    bool     in_reset = false, ever_reset = false, seen = false;
    bool     sign_cleared = false, last_look_clear = false, cleared_after_look = false;
    bool     events_cleared = false, power_asked = false, fault_raised = false;
    bool     in_power_call = false;
    bool     set_coherency = false, set_groups = false, set_varyings = false;
    uint32_t asked[3] = {}, first_shown[3] = {};
    bool     shown[3] = {};
    uint64_t came[3] = {}, full_look[3] = {}, gone[3] = {};
};

}  // namespace model

#endif
