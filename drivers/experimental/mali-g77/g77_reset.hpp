// SPDX-License-Identifier: MIT
//
// Mali-G77: reset the GPU from any state, then bring up its L2, cores and tiler.
//
// Both operations are meant to run under a lock with interrupts off. They only
// spin, never sleep or log, and their waits add up to at most 20 ms (reset) and
// 15 ms (power_up), plus the time of the register accesses.
//
// Io is any type with
//   uint32_t read(uint32_t offset);
//   void     write(uint32_t offset, uint32_t value);
//   void     delay_us(uint32_t n);   // busy
//   uint64_t now_us();               // for the report only; may always be 0
// whose accesses reach the GPU in the order in which they are made.

#ifndef G77_RESET_HPP
#define G77_RESET_HPP

#include <stddef.h>
#include <stdint.h>

namespace g77::bring_up {

enum class Failure : uint8_t {
    none,
    mask_refused, // power_up was given an empty mask; the GPU wasn't touched
    reset,        // the GPU may still be writing to memory; only reset() says this
    l2,
    cores,
    tiler,
    lost_again, // a part was ready and then no longer was
};

struct PowerMasks {
    uint32_t cores;
    uint32_t tiler;
    uint32_t l2;
};

// What now_us() told for each wait; 0 for a wait that didn't take place.
// Each counts from its own request.
struct WaitTimes {
    uint64_t soft_reset;
    uint64_t hard_reset; // until the sign was first seen; the wait itself is longer
    uint64_t settle;
    uint64_t l2;
    uint64_t cores;
    uint64_t tiler;
};

struct Result {
    Failure failure;
    bool needed_hard_reset;
    uint32_t last_offset;         // the register looked at last in a wait ...
    uint32_t last_value;          // ... and what it read; after a failure, the culprit
    PowerMasks ready_after_reset; // from reset(): read before anything was asked for
    WaitTimes waits;

    constexpr bool fine() const { return failure == Failure::none; }
};

namespace detail {

namespace reg {
inline constexpr uint32_t events = 0x020;
inline constexpr uint32_t events_clear = 0x024;
inline constexpr uint32_t gpu_mask = 0x028;
inline constexpr uint32_t command = 0x030;
inline constexpr uint32_t cores_ready = 0x140;
inline constexpr uint32_t tiler_ready = 0x150;
inline constexpr uint32_t l2_ready = 0x160;
inline constexpr uint32_t cores_on = 0x180;
inline constexpr uint32_t tiler_on = 0x190;
inline constexpr uint32_t l2_on = 0x1A0;
inline constexpr uint32_t cores_moving = 0x200;
inline constexpr uint32_t tiler_moving = 0x210;
inline constexpr uint32_t l2_moving = 0x220;
inline constexpr uint32_t coherency = 0x304;
inline constexpr uint32_t vertex_groups = 0xF00;
inline constexpr uint32_t varyings = 0xF04;
inline constexpr uint32_t job_mask = 0x1008;
inline constexpr uint32_t mmu_mask = 0x2008;
} // namespace reg

inline constexpr uint32_t reset_done = 1u << 8;
inline constexpr uint32_t fault = 1u << 0;
inline constexpr uint32_t many_faults = 1u << 7;
inline constexpr uint32_t caches_clean = 1u << 17;

inline constexpr uint32_t soft_reset = 1;
inline constexpr uint32_t hard_reset = 2;

inline constexpr uint32_t coherency_none = 31;
inline constexpr uint32_t vertices_per_group = 15u << 16;
inline constexpr uint32_t varyings_workaround = 1u << 29; // TTRX_2968, TTRX_3162

inline constexpr uint32_t step_us = 2;
inline constexpr uint32_t soft_limit_us = 10000;
inline constexpr uint32_t hard_limit_us = 10000;
inline constexpr uint32_t settle_limit_us = 10;
// Settling is paid from the L2's 5 ms, so that all waits together stay at 35 ms.
inline constexpr uint32_t l2_limit_us = 5000 - settle_limit_us;
inline constexpr uint32_t unit_limit_us = 5000; // cores and tiler, each

// Looks until look() is content or the limit is spent. Only our own delays
// count, because now_us() may stand still or jump. The limit is tested after a
// look, so the last look always comes when all of the time is over.
template <class Io, class Look> inline bool wait(Io &io, uint32_t limit_us, Look look) {
    for (uint32_t spent = 0;; spent += step_us) {
        if (look()) return true;
        if (spent >= limit_us) return false;
        io.delay_us(step_us);
    }
}

// A read whose value the caller will want to see if it was the last one.
template <class Io> inline uint32_t look_at(Io &io, Result &r, uint32_t offset) {
    r.last_offset = offset;
    r.last_value = io.read(offset);
    return r.last_value;
}

template <class Io> inline bool all_ready(Io &io, Result &r, uint32_t offset, uint32_t wanted) {
    return (look_at(io, r, offset) & wanted) == wanted;
}

// Asks for the cores or the tiler and waits for them. The L2 must be ready.
template <class Io>
inline bool power_unit(Io &io, Result &r, uint32_t request, uint32_t ready, uint32_t wanted,
                       uint32_t l2_wanted, Failure own, uint64_t &took) {
    const uint64_t start = io.now_us();
    io.write(request, wanted);

    bool l2_lost = false;
    const bool stopped = wait(io, unit_limit_us, [&] {
        if (all_ready(io, r, ready, wanted)) return true;
        // Without the L2 they never come: its sign was a wrong one.
        l2_lost = !all_ready(io, r, reg::l2_ready, l2_wanted);
        return l2_lost;
    });
    took = io.now_us() - start;

    if (l2_lost)
        r.failure = Failure::lost_again;
    else if (!stopped && !all_ready(io, r, ready, wanted)) // shows the culprit's register
        r.failure = own;
    return r.fine();
}

// The order among the three has no reason.
template <class Io> inline void close_interrupts(Io &io) {
    io.write(reg::gpu_mask, 0);
    io.write(reg::job_mask, 0);
    io.write(reg::mmu_mask, 0);
}

} // namespace detail

// Stops whatever the GPU does and leaves it reset, with its interrupts closed.
// After Failure::reset the GPU may still write to any memory it knew.
template <class Io> [[nodiscard]] inline Result reset(Io &io) {
    using namespace detail;
    Result r{};

    // Closed first: from here on an interrupt would report on jobs that are
    // about to vanish.
    close_interrupts(io);

    // The sign of an earlier reset stays until cleared and would pass for ours.
    io.write(reg::events_clear, reset_done);
    uint64_t start = io.now_us();
    io.write(reg::command, soft_reset);

    // Until the sign is seen, only the event registers may be touched.
    const bool soft_came =
        wait(io, soft_limit_us, [&] { return (look_at(io, r, reg::events) & reset_done) != 0; });
    r.waits.soft_reset = io.now_us() - start;

    if (!soft_came) {
        // The soft reset had its full time to let bus transfers end, and the
        // wait's last look came after that time. Now only cutting them off is left.
        r.needed_hard_reset = true;
        io.write(reg::events_clear, reset_done);
        start = io.now_us();
        io.write(reg::command, hard_reset);

        // The soft reset may still end late and give the same sign while the hard
        // one is at work. The two can't be told apart, so the first sign is only
        // timed, and believed when the hard reset has had its full time too.
        bool hard_came = false;
        (void)wait(io, hard_limit_us, [&] {
            if ((look_at(io, r, reg::events) & reset_done) != 0 && !hard_came) {
                hard_came = true;
                r.waits.hard_reset = io.now_us() - start;
            }
            return false;
        });
        if (!hard_came) {
            r.waits.hard_reset = io.now_us() - start;
            r.failure = Failure::reset;
            return r; // no more writes: they might land in a running reset
        }
    }

    // Read before anything else, to learn what a reset leaves switched on.
    r.ready_after_reset.l2 = io.read(reg::l2_ready);
    r.ready_after_reset.cores = io.read(reg::cores_ready);
    r.ready_after_reset.tiler = io.read(reg::tiler_ready);

    // Whether a reset changes the masks isn't known.
    close_interrupts(io);
    return r;
}

// Gives the GPU its settings and switches on the parts in the masks. Only after
// a reset() that was fine. After a failure nothing is switched off again.
template <class Io> [[nodiscard]] inline Result power_up(Io &io, const PowerMasks &masks) {
    using namespace detail;
    Result r{};

    // Waiting for no bits at all would succeed at once.
    if (masks.l2 == 0 || masks.cores == 0 || masks.tiler == 0) {
        r.failure = Failure::mask_refused;
        return r;
    }

    // Written while everything is still off, because a part may take up its
    // settings when it comes on. The order among the three has no reason.
    io.write(reg::coherency, coherency_none);
    io.write(reg::varyings, varyings_workaround);
    io.write(reg::vertex_groups, vertices_per_group);

    // A ready bit left over from before the reset would be believed below, so
    // give it, and any change under way, a moment to go. A part that simply
    // stayed on never goes quiet; that is no failure, the ready bits decide.
    uint64_t start = io.now_us();
    (void)wait(io, settle_limit_us, [&] {
        const uint32_t busy = ((io.read(reg::l2_ready) | io.read(reg::l2_moving)) & masks.l2) |
                              ((io.read(reg::cores_ready) | io.read(reg::cores_moving)) & masks.cores) |
                              ((io.read(reg::tiler_ready) | io.read(reg::tiler_moving)) & masks.tiler);
        return busy == 0;
    });
    r.waits.settle = io.now_us() - start;

    // Between the reset and the first request: a dying job can't add to these
    // events any more, and a fault of the power-up itself can't be wiped out.
    io.write(reg::events_clear, fault | many_faults | reset_done | caches_clean);

    // The L2 alone first: cores and tiler reach memory through it.
    start = io.now_us();
    io.write(reg::l2_on, masks.l2);
    const bool l2_came = wait(io, l2_limit_us, [&] { return all_ready(io, r, reg::l2_ready, masks.l2); });
    r.waits.l2 = io.now_us() - start;
    if (!l2_came) {
        r.failure = Failure::l2;
        return r;
    }

    // The tiler only when all cores are ready. No need for it is known, but no
    // other order has ever run after a reset on this device.
    if (!power_unit(io, r, reg::cores_on, reg::cores_ready, masks.cores, masks.l2, Failure::cores,
                    r.waits.cores))
        return r;
    if (!power_unit(io, r, reg::tiler_on, reg::tiler_ready, masks.tiler, masks.l2, Failure::tiler,
                    r.waits.tiler))
        return r;

    // Everything once more after the last one came: a sign that was there too
    // early shows here. Stops at the first part that is gone.
    if (!all_ready(io, r, reg::l2_ready, masks.l2) || !all_ready(io, r, reg::cores_ready, masks.cores) ||
        !all_ready(io, r, reg::tiler_ready, masks.tiler))
        r.failure = Failure::lost_again;
    return r;
}

} // namespace g77::bring_up

#endif // G77_RESET_HPP
