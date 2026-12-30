// SPDX-License-Identifier: MIT
#pragma once
/* Whether something is plugged into the 3.5 mm jack. The jack and the speakers' amplifiers hang on the same headphone buffer
 * of the MT6359, and nothing in the hardware switches the speakers off for headphones: mt6893_audio_path.hpp does, by
 * looking here at every tick. The power chip debounces the contact itself. Its two interrupts and the detection of
 * the plug's kind (a headset's microphone and buttons) are not used.
 *
 * The state register holds the answer twice. Bits 1 and 0 follow the contact. Bits 7 and 6 are the debounced answer, and
 * they stay at the first change until somebody acknowledges it: on the handheld, five plugs pulled out after that did not
 * move them. So "empty" is only what both say, and if they differ for a while, Watch sets the detection up again.
 *
 * To acknowledge the change alone is not enough: the answer goes back to "empty", but that is a new change, which waits in
 * kInterrupt, and until the next set-up nothing moves any more, not even bits 1 and 0. On the handheld two plugs that
 * went in after that were not seen for 45 s each, and a set-up showed the third at once. So "empty" also counts only while
 * no change waits, and each start of a stream that may use the speakers begins with a set-up.
 *
 * Registers and the set-up in kSetUp are from Linux's sound/soc/codecs/mt6359-accdet.c (GPL-2.0), through a written
 * description, and in its order. To be rewritten from the facts alone. Watch and the rules above are ours. */

#include <stdint.h>

#include "mt6893_audio_codec.hpp"

namespace malum::mt6893_audio::jack {

enum class State : uint8_t { Empty, Plugged, Unknown };
/* The boot argument malum_audio_jack. Ignore: as if it were always empty. Test: look and log, but the speakers never go on.
 * Headphones: the speakers never go on, and there is sound only while something is plugged in. */
enum class Mode : uint32_t { Ignore, Follow, Test, Headphones };

inline constexpr uint16_t kStateRegister = 0x26BCu, kInterrupt = 0x26ACu, kInterruptStatus = 0x2334u;

inline constexpr State state_of(uint16_t value) noexcept {
    if (value == 0xFFFFu) return State::Unknown; /* nobody answers */
    if ((value & 0xFFu) == 0xFFu) return State::Empty;
    return (value & 0xC0u) == 0u && (value & 3u) != 3u ? State::Plugged : State::Unknown;
}

/* The two answers differ: the debounced one is an old one. */
inline constexpr bool is_old(uint16_t value) noexcept {
    const uint16_t kept = value & 0xC0u;
    return value != 0xFFFFu && ((kept == 0u && (value & 3u) == 3u) || (kept == 0xC0u && (value & 3u) != 3u));
}

/* Once, after codec::set_up(). It runs on the 32 kHz clock and stays on. */
inline constexpr CodecWrite kSetUp[] = {
    {0x268Au, 0x0001u, 0x0000u, 0u},    {0x268Au, 0x0400u, 0x0000u, 0u}, /* Linux sets these for a plug */
    {0x252Cu, 0x1800u, 0x0000u, 0u},    {0x268Au, 0x0002u, 0x0002u, 2000u},
    {0x268Au, 0x0002u, 0x0000u, 1000u},                                  /* reset of its state machine */
    {0x2698u, 0xFFFFu, 0x0800u, 0u},    {0x269Au, 0xFFFFu, 0x0800u, 0u}, /* debounce times */
    {0x269Eu, 0xFFFFu, 0x0020u, 0u},    {0x26A0u, 0xFFFFu, 0x0044u, 0u},
    {0x26A4u, 0xF0FFu, 0x5035u, 0u},    {0x26A6u, 0xFFFFu, 0x000Eu, 0u},
    {0x2320u, 0x0002u, 0x0002u, 0u},    {0x2320u, 0x0002u, 0x0000u, 0u}, /* reset of the block */
    {0x2528u, 0x3070u, 0x0000u, 0u},    {0x268Eu, 0xFFFFu, 0x04FFu, 0u}, /* how often it looks */
    {0x2690u, 0xFFFFu, 0x04FFu, 0u},    {0x2692u, 0xFFFFu, 0x81F0u, 0u},
    {0x2528u, 0x3004u, 0x3004u, 0u},    {0x252Cu, 0x008Fu, 0x008Fu, 0u}, /* the voltage on the contact */
    {0x2530u, 0x0004u, 0x0004u, 0u},    {0x2532u, 0x0100u, 0x0100u, 0u},
    {0x24E2u, 0x0001u, 0x0001u, 0u},    {0x2532u, 0x0003u, 0x0003u, 0u},
    {0x252Eu, 0xFFFFu, 0x0000u, 0u},    {0x2694u, 0xFFFFu, 0x0041u, 0u},
    {0x26AEu, 0xFFFFu, 0x0027u, 0u},    {0x26ACu, 0x7000u, 0x1000u, 0u},
    {0x26B0u, 0xFFFFu, 0x0100u, 0u},    {0x268Au, 0x1000u, 0x0000u, 0u},
    {0x268Cu, 0xFFFFu, 0x0067u, 0u},    {0x268Au, 0x0040u, 0x0040u, 0u}, /* on */
};

/* "Seen", for both interrupts: the chip clears its own bits 2 and 0 within a millisecond. */
inline constexpr CodecWrite kSeen = {kInterrupt, 0x0500u, 0x0500u, 1000u},
                            kSeenEnd = {kInterrupt, 0x0500u, 0x0000u, 0u},
                            kClear = {kInterruptStatus, 0xFFFFu, 0x0060u,
                                      0u}; /* the two to clear, no other */
inline constexpr CodecWrite kOff[] = {{0x268Au, 0x0040u, 0x0000u, 0u}};

/* The detection is on and as it was set up. Otherwise its answer means nothing. */
inline constexpr CodecWrite kReady[] = {
    {0x268Au, 0x1443u, 0x0040u, 0u},
    {0x268Cu, 0xFFFFu, 0x0067u, 0u},
    {0x2528u, 0x3074u, 0x3004u, 0u},
    {0x2532u, 0x0103u, 0x0103u, 0u},
    {0x252Cu, 0x188Fu, 0x008Fu, 0u},
    {kInterrupt, 0x7500u, 0x1000u, 0u}, /* and no acknowledgement under way */
};
/* The supply of a headset's microphone. Linux may leave it on; what it should be is not known, so it is only logged. */
inline constexpr uint16_t kHeadsetSupply = 0x2528u;

inline constexpr uint16_t kPlugWaits = 0x0004u; /* in kInterrupt: a change that nobody has acknowledged */

/* In ticks of 10 ms: after a set-up its answer does not count yet. */
inline constexpr uint32_t kSettleTicks = 30u;
/* Also in ticks: how long the two answers may differ, the time for one repair to work, and the pause between later ones.
 * After kMostRepairs without an effect the jack stays "not clear", and the speakers off, until the next start. */
inline constexpr uint32_t kOldTicks = 5u, kRepairTicks = 20u, kPauseTicks = 100u, kMostRepairs = 6u;
/* A test of the detection logs so many changes per start, then only those of the answer. */
inline constexpr uint32_t kRawChanges = 100u;
/* Until its first answer counts. The debounce time is a sixteenth of a second, and it may need several. */
inline constexpr uint32_t kFirstAnswerUs = 300000u;

/* What a test has seen, to be logged once more at its end: the log that survives the restart has lost its middle by then. */
struct Notes {
    static constexpr uint32_t kMost = 64u;
    struct Note {
        uint32_t ms;
        uint16_t state;
        uint8_t step, repairs;
    } notes[kMost] = {};
    uint32_t count = 0u; /* also of those without room */
    uint8_t step = 0u;

    void add(uint32_t ms, uint16_t state, uint32_t repairs) noexcept {
        if (count++ < kMost) notes[count - 1u] = {ms, state, step, static_cast<uint8_t>(repairs)};
    }
    template <class Say> void tell(Say say) const noexcept {
        const uint32_t kept = count < kMost ? count : kMost;
        for (uint32_t i = 0u; i < kept; ++i)
            say(notes[i]);
    }
};

/* `Hw` as in mt6893_audio_path.hpp, and void say_jack(uint16_t state, uint16_t interrupt, uint16_t status, uint16_t kind,
 * uint16_t control, uint32_t repairs), which adds the time. repairs: since the last clear answer. */
template <class Hw> class Watch {
  public:
    explicit constexpr Watch(Hw &hw) noexcept : hw_(hw) {}

    /* Once, with the codec set up. */
    bool set_up() noexcept {
        if (hw_.jack_mode() == Mode::Ignore) return true;
        if (!all(kSetUp)) return false;
        hw_.wait_us(kFirstAnswerUs);
        return true;
    }

    /* The same while it runs, for a test: with what the chip says right after it. */
    bool set_up_again() noexcept {
        if (hw_.jack_mode() != Mode::Test) return false;
        const bool good = all(kOff) && set_up();
        ready_ = is_ready();
        settle_ = old_ = 0u;
        (void)look();
        return good && ready_;
    }

    /* At each start of the stream. Anything but a clear and steady "empty" keeps the speakers off. */
    State begin() noexcept {
        lines_ = old_ = repairs_ = settle_ = 0u;
        /* Whatever the detection has missed since the last stream ends here, before the speakers go on. */
        const Mode mode = hw_.jack_mode();
        ready_ = mode == Mode::Headphones && is_ready();
        const bool plugged = ready_ && look() == State::Plugged; /* then nothing can have been missed */
        if ((mode == Mode::Follow || mode == Mode::Headphones) && !plugged) {
            if (!(all(kOff) && acknowledge() && set_up())) hw_.say("the plug detection does not answer");
        }
        ready_ = is_ready();
        for (uint32_t i = 0u; i < 5u; ++i) {
            if (look() != State::Empty) return state_;
            hw_.wait_us(1000u);
        }
        return state_;
    }

    /* While nothing plays: only a look, nothing is set up or acknowledged. Not clear before the first begin(). */
    State glance() noexcept { return look(); }

    /* At every tick. */
    State follow() noexcept {
        (void)look();
        if (hw_.jack_mode() == Mode::Ignore) return state_;
        if (settle_ != 0u) {
            if (--settle_ == 0u) say_waiting();
            return state_ = State::Unknown;
        }
        if (ready_ && !is_old(value_) && !blind_) {
            old_ = 0u;
            if (state_ != State::Unknown) repairs_ = 0u;
        } else if (repairs_ < kMostRepairs && ++old_ >= (repairs_ == 0u   ? kOldTicks
                                                         : repairs_ == 1u ? kRepairTicks
                                                                          : kPauseTicks)) {
            old_ = 0u;
            repair();
        }
        return state_;
    }

    State state() const noexcept { return state_; } /* as last seen */

  private:
    /* Twice: a write of some bits is refused if one of the others changes just then, as those of kInterrupt do by themselves. */
    bool put(const CodecWrite &w) noexcept {
        const bool good = hw_.pmic(w.reg, w.mask, w.value) || hw_.pmic(w.reg, w.mask, w.value);
        if (good && w.wait_us != 0u) hw_.wait_us(w.wait_us);
        return good;
    }
    template <uint32_t n> bool all(const CodecWrite (&list)[n]) noexcept {
        for (const CodecWrite &w : list)
            if (hw_.ending() || !put(w)) return false;
        return true;
    }
    bool acknowledge() noexcept {
        const bool seen = put(kSeen), ended = put(kSeenEnd); /* the end in any case */
        return seen && ended && put(kClear);
    }

    bool is_ready() noexcept {
        if (hw_.jack_mode() == Mode::Ignore) return true;
        for (const CodecWrite &w : kReady) {
            uint16_t now = 0u;
            if (hw_.pmic_read(w.reg, now) && (now & w.mask) == w.value) continue;
            hw_.say("the plug detection is not as written", w.reg, now);
            return false;
        }
        return true;
    }

    /* The set-up comes last: a change that is acknowledged while the detection runs leaves it blind. */
    void repair() noexcept {
        if (hw_.ending()) return;
        ++repairs_;
        const bool good = all(kOff) && acknowledge() && all(kSetUp);
        ready_ = is_ready();
        settle_ = kSettleTicks;
        state_ = State::Unknown;
        hw_.say(good ? "the plug detection is set up again" : "the plug detection does not answer");
        if (repairs_ == kMostRepairs) hw_.say("the plug detection is stuck: the speakers stay off");
    }

    State look() noexcept {
        if (hw_.jack_mode() == Mode::Ignore) return state_ = State::Empty;
        uint16_t value = 0xFFFFu;
        if (!hw_.pmic_read(kStateRegister, value)) value = 0xFFFFu;
        if (hw_.jack_mode() == Mode::Test) log_change(value);
        value_ = value;
        state_ = ready_ ? state_of(value) : State::Unknown;
        blind_ = false;
        if (state_ == State::Empty) {
            uint16_t waiting = 0u;
            blind_ = !hw_.pmic_read(kInterrupt, waiting) || (waiting & kPlugWaits) != 0u;
            if (blind_ && hw_.jack_mode() != Mode::Test) state_ = State::Unknown;
        }
        return state_;
    }
    void say_waiting() noexcept {
        uint16_t waiting = 0xFFFFu;
        (void)hw_.pmic_read(kInterrupt, waiting);
        hw_.say((waiting & kPlugWaits) == 0u ? "the plug detection waits for a plug"
                                             : "the plug detection holds a change",
                kInterrupt, waiting);
    }

    void log_change(uint16_t value) noexcept {
        const bool raw = lines_ < kRawChanges;
        if (seen_ && (raw ? value == logged_ : state_of(value) == state_of(logged_))) return;
        seen_ = true;
        logged_ = value;
        uint16_t more[4] = {};
        constexpr uint16_t kMore[4] = {kInterrupt, kInterruptStatus, 0x26BAu, 0x268Au};
        for (uint32_t i = 0u; i < 4u; ++i)
            if (!hw_.pmic_read(kMore[i], more[i])) more[i] = 0xFFFFu;
        hw_.say_jack(value, more[0], more[1], more[2], more[3], repairs_);
        if (raw && ++lines_ == kRawChanges) hw_.say("the jack: from now on only changes of the answer");
    }

    Hw &hw_;
    uint32_t lines_ = 0u, old_ = 0u, repairs_ = 0u, settle_ = 0u;
    uint16_t value_ = 0xFFFFu, logged_ = 0u;
    State state_ = State::Unknown;
    bool ready_ = false, seen_ = false, blind_ = false;
};

} // namespace malum::mt6893_audio::jack
