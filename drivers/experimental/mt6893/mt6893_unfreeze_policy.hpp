// SPDX-License-Identifier: MIT
#pragma once
/* When does the desktop stand still for good, and what to do then? No kernel calls: tests/mt6893_unfreeze_test.cpp.
 *
 * A still picture is no sign: WindowServer sends nothing while nothing changes. So only a question that stayed without an answer
 * counts:
 *   Picture    WindowServer handed over a picture and it does not get onto the panel.
 *   Pointer    somebody moves the pointer, which is on the screen, and no swap comes. Each move of it needs one.
 *   Frames     the display is on and its frames have stopped.
 *   Gone       WindowServer was there, has gone and does not come back.
 * With the display off, during a shutdown and after a gap in the time they begin anew. While the cores are busy the time counts only a quarter.
 *
 * First WindowServer is ended: launchd starts it again, and with its clients the GPU driver ends its jobs. That logs the user
 * out. The GPU alone needs no step here: its driver resets it after a hang and goes on. If the new WindowServer does not
 * come to a picture, or the desktop stands still again within ten minutes, or no program can help, the Mac restarts. */

#include <stdint.h>

namespace malum::mt6893_unfreeze {

inline constexpr uint32_t kStepMs = 1000u; /* how often to ask */
inline constexpr uint32_t kGapMs = 5000u;  /* longer without a look: asleep, or stopped as a whole */
inline constexpr uint32_t kPictureMs =
    20000u; /* the GPU's part ends after 4 s at most, and then the CPU does it */
inline constexpr uint32_t kPointerMs = 20000u; /* since the first move without an answer */
inline constexpr uint32_t kMoves = 6u;         /* looks in which the pointer had moved again */
inline constexpr uint32_t kFramesMs = 15000u;  /* polling starts after a second without the interrupt */
inline constexpr uint32_t kGoneMs = 120000u;   /* a logout takes a few seconds */
inline constexpr uint32_t kReturnMs = 120000u; /* the new WindowServer's first swap */
inline constexpr uint32_t kAgainMs = 600000u;  /* ended once already, not long ago */
inline constexpr uint32_t kGoodMs =
    900000u; /* so long without a fault: the restarts before no longer count */
inline constexpr uint32_t kBusyPercent = 90u; /* of all cores together */
inline constexpr uint32_t kRestarts = 2u;     /* in a row, then it stays as it is */

struct Sample {
    uint64_t now_ms = 0u;
    bool on = false;       /* the display is meant to show something */
    bool client = false;   /* WindowServer has the display open */
    bool waiting = false;  /* it has handed over a picture that is not on the panel yet */
    bool pointer = false;  /* the pointer is on the screen */
    bool stopping = false; /* the system goes down */
    uint32_t busy = 0u;    /* percent of all cores */
    /* All of these only count up. */
    uint64_t frames = 0u, pictures = 0u, swaps = 0u, moves = 0u;
    uint32_t clients = 0u; /* how often WindowServer has opened the display */
};

enum class Why : uint8_t { None, Picture, Pointer, Frames, Gone, NoReturn };
enum class Step : uint8_t { Nothing, Recovered, EndWindowServer, RestartMac };
struct Answer {
    Step step = Step::Nothing;
    Why why = Why::None;
};

inline constexpr const char *text(Why why) noexcept {
    switch (why) {
    case Why::Picture:
        return "a picture does not get onto the panel";
    case Why::Pointer:
        return "the pointer moves, and WindowServer does not answer";
    case Why::Frames:
        return "the display makes no more frames";
    case Why::Gone:
        return "WindowServer has gone";
    case Why::NoReturn:
        return "the new WindowServer shows nothing";
    default:
        return "nothing";
    }
}

/* One way of a mouse, and how it turns: true at the end of each stretch of kFar or more that comes after one in the other
 * direction. An edge of the screen may have stopped the first, but not the second. */
class Turns {
  public:
    static constexpr int32_t kFar = 40; /* counts */

    bool by(int32_t d) noexcept {
        d = d > 1000 ? 1000 : d < -1000 ? -1000 : d;
        at_ += d;
        const int32_t sign = end_ < 0 ? -1 : 1;
        if (end_ * sign < kFar) { /* the first stretch is not long enough yet */
            if (at_ * at_ > end_ * end_) end_ = at_;
        } else if ((at_ - end_) * sign > 0) {
            at_ = end_ = sign * kFar;
        } else if ((end_ - at_) * sign >= kFar) {
            at_ = end_ = -sign * kFar;
            return true;
        }
        return false;
    }

  private:
    int32_t at_ = 0, end_ = 0; /* where it is, and the far end of the stretch that began at 0 */
};

/* Moves of a pointer that must show on the screen. */
class Moves {
  public:
    static constexpr int32_t kFar = 655; /* of 32767, for a pointer that goes to where the finger is */

    bool to(int32_t x, int32_t y) noexcept {
        const int32_t dx = x - x_, dy = y - y_;
        const bool moved = known_ && (dx >= kFar || dx <= -kFar || dy >= kFar || dy <= -kFar);
        if (known_ && !moved) return false;
        known_ = true;
        x_ = x;
        y_ = y;
        return moved;
    }
    bool by(int32_t dx, int32_t dy) noexcept {
        const bool x = across_.by(dx), y = down_.by(dy);
        return x || y;
    }

  private:
    bool known_ = false;
    int32_t x_ = 0, y_ = 0;
    Turns across_, down_;
};

class Policy {
  public:
    Answer step(const Sample &s) noexcept {
        const uint64_t passed = started_ ? s.now_ms - last_.now_ms : 0u;
        const bool gap = !started_ || passed > kGapMs || s.stopping;
        const uint32_t dt = gap ? 0u : static_cast<uint32_t>(passed),
                       add = s.busy >= kBusyPercent ? dt / 4u : dt;
        const Sample before = started_ ? last_ : s;
        started_ = true;
        last_ = s;
        if (done_) return {};
        seen_ = seen_ || s.client;
        if (gap) {
            begin();
            return {};
        }
        grow(good_, dt);
        grow(since_, dt);
        if (returning_) return wait_for_it(s, add);

        const bool shows = s.on && s.client;
        count(picture_, shows && s.waiting && s.pictures == before.pictures, add);
        count(frames_, s.on && s.frames == before.frames, add);
        count(gone_, seen_ && !s.client, add);
        const bool silent = shows && s.pointer && s.swaps == before.swaps;
        moves_ = silent ? moves_ + (s.moves != before.moves) : 0u;
        count(pointer_, moves_ != 0u, add);

        if (gone_ >= kGoneMs) return restart(Why::Gone);
        if (frames_ >= kFramesMs) return restart(Why::Frames);
        if (picture_ >= kPictureMs) return end_it(Why::Picture);
        if (pointer_ >= kPointerMs && moves_ >= kMoves) return end_it(Why::Pointer);
        return {};
    }
    /* No fault for so long that earlier restarts do not matter any more. */
    bool good() const noexcept { return good_ >= kGoodMs; }
    /* Nothing was done about the last answer: look on as if it had not been. */
    void forget() noexcept { *this = Policy(); }

  private:
    static void grow(uint32_t &time, uint32_t dt) noexcept { time = time > ~0u - dt ? ~0u : time + dt; }
    static void count(uint32_t &time, bool still, uint32_t dt) noexcept {
        if (still)
            grow(time, dt);
        else
            time = 0u;
    }
    void begin() noexcept { picture_ = frames_ = gone_ = pointer_ = moves_ = 0u; }
    Answer restart(Why why) noexcept {
        done_ = true;
        return {Step::RestartMac, why};
    }
    Answer end_it(Why why) noexcept {
        good_ = 0u;
        if (since_ < kAgainMs) return restart(why);
        begin();
        returning_ = true;
        return_ = 0u;
        clients_ = last_.clients;
        return {Step::EndWindowServer, why};
    }
    Answer wait_for_it(const Sample &s, uint32_t add) noexcept {
        grow(return_, add);
        if (s.clients == clients_ || !s.client) {
            swaps_ = s.swaps;
        } else if (s.swaps != swaps_) {
            returning_ = false;
            since_ = 0u;
            return {Step::Recovered, Why::None};
        }
        return return_ >= kReturnMs ? restart(Why::NoReturn) : Answer{};
    }

    Sample last_{};
    bool started_ = false, seen_ = false, returning_ = false, done_ = false;
    uint32_t picture_ = 0u, frames_ = 0u, gone_ = 0u, pointer_ = 0u, moves_ = 0u, return_ = 0u;
    uint32_t good_ = 0u, since_ = ~0u; /* since WindowServer was ended */
    uint32_t clients_ = 0u;
    uint64_t swaps_ = 0u;
};

} // namespace malum::mt6893_unfreeze
