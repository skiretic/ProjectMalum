// SPDX-License-Identifier: MIT
#pragma once
/* Whether something is plugged into the 3.5 mm jack. The jack and the speakers' amplifiers hang on the same headphone buffer
 * of the MT6359, and nothing in the hardware switches the speakers off for headphones: mt6893_audio_path.hpp does, by
 * looking here at every tick. mt6359_plug.hpp has the detection itself. Here are the modes of the boot argument, the log, and what
 * a hands-on test notes. */

#include <stdint.h>

#include "mt6359_plug.hpp"

namespace malum::mt6893_audio::jack {

enum class State : uint8_t { Empty, Plugged, Unknown };
/* The boot argument malum_audio_jack. Ignore: as if it were always empty. Test: look and log, but the speakers never go on.
 * Headphones: the speakers never go on, and there is sound only while something is plugged in. */
enum class Mode : uint32_t { Ignore, Follow, Test, Headphones };

inline constexpr uint16_t kStateRegister = 0x26BCu;
/* The supply of a headset's microphone. Linux may leave it on; what it should be is not known, so it is only logged. */
inline constexpr uint16_t kHeadsetSupply = 0x2528u;

/* A test of the detection logs so many changes per start, then only those of the answer. */
inline constexpr uint32_t kRawChanges = 100u;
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
    explicit constexpr Watch(Hw &hw) noexcept : hw_(hw), chip_(hw), plug_(chip_) {}
    Watch(const Watch &) = delete;
    Watch &operator=(const Watch &) = delete;

    /* Once. About 0.3 s. */
    bool set_up() noexcept { return ignored() || plug_.arrange(); }

    /* The same while it runs, for a test: with what the chip says right after it. */
    bool set_up_again() noexcept {
        if (hw_.jack_mode() != Mode::Test) return false;
        const bool good = plug_.arrange();
        (void)keep(plug_.glance());
        return good;
    }

    /* At each start of the stream. Anything but a clear and steady "empty" keeps the speakers off. */
    State begin() noexcept {
        lines_ = 0u;
        if (ignored()) return state_ = State::Empty;
        /* Only headphones: a plug that is seen needs no new set-up, and the sound comes at once. */
        return keep(plug_.at_start(hw_.jack_mode() == Mode::Follow));
    }

    /* While nothing plays: only a look, nothing is set up or acknowledged. Not clear before the first begin(). */
    State glance() noexcept { return ignored() ? state_ = State::Empty : keep(plug_.glance()); }

    /* At every tick. */
    State follow() noexcept { return ignored() ? state_ = State::Empty : keep(plug_.tick()); }

    State state() const noexcept { return state_; } /* as last seen */

  private:
    /* What mt6359_plug.hpp needs. */
    struct Chip {
        constexpr explicit Chip(Hw &hw) noexcept : hw(hw) {}
        bool change(uint16_t reg, uint16_t mask, uint16_t value) noexcept {
            return hw.pmic(reg, mask, value);
        }
        bool read(uint16_t reg, uint16_t &value) noexcept { return hw.pmic_read(reg, value); }
        void wait_us(uint32_t us) noexcept { hw.wait_us(us); }
        bool stopping() noexcept { return hw.ending(); }
        void note(mt6359_plug::What what, uint16_t reg, uint16_t value) noexcept {
            using What = mt6359_plug::What;
            switch (what) {
            case What::set_up_again:
                repaired = true;
                return hw.say("the plug detection is set up again", reg, value);
            case What::no_answer:
            case What::write_failed:
                return hw.say("the plug detection does not answer", reg, value);
            case What::reads_differently:
                return hw.say("the plug detection is not as written", reg, value);
            case What::other_setting:
                return hw.say("the plug detection: a setting that does not count reads otherwise", reg,
                              value);
            case What::change_stays:
                return hw.say("the plug detection holds a change", reg, value);
            case What::given_up:
                return hw.say("the plug detection is stuck: the speakers stay off", reg, value);
            case What::waits_for_plug: /* at every start, too: not a line for each sound */
                if (repaired) hw.say("the plug detection waits for a plug", reg, value);
                repaired = false;
                return;
            }
        }
        Hw &hw;
        bool repaired = false;
    };

    bool ignored() noexcept { return hw_.jack_mode() == Mode::Ignore; }
    State keep(mt6359_plug::Result now) noexcept {
        if (hw_.jack_mode() == Mode::Test) log_change();
        return state_ = now == mt6359_plug::Result::empty     ? State::Empty
                        : now == mt6359_plug::Result::plugged ? State::Plugged
                                                              : State::Unknown;
    }

    /* Only a test: a look of its own, since the detection does not look while its answer does not count. */
    void log_change() noexcept {
        uint16_t value = 0xFFFFu;
        if (!hw_.pmic_read(kStateRegister, value)) value = 0xFFFFu;
        /* What the register alone says. Whether a change waits is in the line. */
        const auto answer = [](uint16_t v) { return mt6359_plug::decide(v, 0u, true); };
        const bool raw = lines_ < kRawChanges;
        if (seen_ && (raw ? value == logged_ : answer(value) == answer(logged_))) return;
        seen_ = true;
        logged_ = value;
        uint16_t more[4] = {};
        constexpr uint16_t kMore[4] = {0x26ACu, 0x2334u, 0x26BAu, 0x268Au};
        for (uint32_t i = 0u; i < 4u; ++i)
            if (!hw_.pmic_read(kMore[i], more[i])) more[i] = 0xFFFFu;
        hw_.say_jack(value, more[0], more[1], more[2], more[3], plug_.raw().repairs);
        if (raw && ++lines_ == kRawChanges) hw_.say("the jack: from now on only changes of the answer");
    }

    Hw &hw_;
    Chip chip_;
    mt6359_plug::Plug<Chip> plug_;
    uint32_t lines_ = 0u;
    uint16_t logged_ = 0u;
    State state_ = State::Unknown;
    bool seen_ = false;
};

} // namespace malum::mt6893_audio::jack
