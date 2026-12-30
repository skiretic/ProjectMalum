// SPDX-License-Identifier: MIT
/* Host test of playback and recording on the MT6893: mt6893_audio_path.hpp and mt6893_audio_recording.hpp against a model of the AFE, its clocks and pins, the codec in
 * the power chip and the two speaker amplifiers. The model is built from the same register facts as the driver, so it
 * checks order, limits and error handling, not those facts. After every single access it looks for what must never be.
 *
 * Hardware facts: sources in drivers/experimental/mt6893/mt6893_audio_afe.hpp and
 * mt6893_audio_path.hpp; for the power chip the tables below, read on the device while it plays and records. */
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <functional>
#include <string>
#include <vector>

#define MALUM_HOST_TEST 1
#include "mt6893_audio_jack_sim.hpp"
#include "mt6893_audio_path.hpp"
#include "mt6893_audio_recording.hpp"
#include "mt6893_pmic.hpp"

using namespace malum;
using namespace malum::mt6893_audio;

#define CHECK(x)                                                                                             \
    do {                                                                                                     \
        if (!(x)) {                                                                                          \
            std::printf("%s:%d: %s\n", __FILE__, __LINE__, #x);                                              \
            std::exit(1);                                                                                    \
        }                                                                                                    \
    } while (0)

constexpr uint64_t kRing = 0x1A3450000ull;
constexpr uint32_t kRingBytes = 12288u * 8u;

constexpr uint16_t kCodecCore = 0x2588u;
constexpr uint16_t both(uint32_t index) {
    return static_cast<uint16_t>(index << 7 | index);
}
struct Expected {
    uint16_t reg, mask, value;
};
/* While it plays, before the amplifiers may go on. The gain is looked at apart. */
constexpr Expected kPlaying[] = {
    {0x07A8, 0x2000, 0x2000}, {0x1C9E, 0x0001, 0x0001}, {0x230C, 0x0066, 0x0000}, {0x2388, 0x0001, 0x0001},
    {0x238A, 0x0001, 0x0001}, {0x2394, 0x0003, 0x0000}, {0x2396, 0x00C5, 0x0000}, {0x239A, 0xFFFF, 0xCBA1},
    {0x239E, 0xFFFF, 0x000B}, {0x24DE, 0xFFFF, 0xC801}, {0x2536, 0x0003, 0x0001}, {0x2588, 0xFFFF, 0x3AFF},
    {0x258A, 0xFFFF, 0x7703}, {0x2590, 0xFFFF, 0x0000}, {0x259A, 0xFFFF, 0xF200}, {0x259C, 0xFFFF, 0x0087},
    {0x259E, 0x0380, 0x0080}, {0x25A0, 0x01C3, 0x0000}, {0x25A2, 0x0011, 0x0001}, {0x25A4, 0x0015, 0x0015},
    {0x2608, 0xFFFF, 0x0000}, {0x00D8, 0x0FFF, 0x0249}, {0x00DE, 0x0007, 0x0001}};
/* While it records. */
constexpr Expected kRecording[] = {
    {0x2508, 0x77C7, 0x5443}, {0x2526, 0xFFFF, 0x0021}, {0x238E, 0x0003, 0x0001}, {0x2388, 0x0001, 0x0001},
    {0x2396, 0x00BD, 0x0000}, {0x23E8, 0xFF00, 0x3900}, {0x2512, 0x007F, 0x0021}, {0x23E0, 0xFFF7, 0x2061},
    {0x23CA, 0xFFFF, 0x0210}, {0x23FA, 0x000F, 0x0000}, {0x2524, 0xFFFF, 0x0004}, {0x00DE, 0x0E00, 0x0200},
    {0x00E4, 0x003F, 0x0009}};
/* The plug detection, set up: without that its answer means nothing. */
constexpr Expected kDetecting[] = {{0x268A, 0x1443, 0x0040}, {0x268C, 0xFFFF, 0x0067},
                                   {0x2528, 0x3074, 0x3004}, {0x252C, 0x188F, 0x008F},
                                   {0x2532, 0x0103, 0x0103}, {0x26AC, 0x7500, 0x1000}};

/* Made-up settings, with some registers in them twice. */
static std::vector<uint8_t> made_up() {
    std::vector<uint8_t> t;
    for (uint32_t i = 0; i + 2u < mt6893_i2c::kTuningPairs; ++i) {
        const auto reg = static_cast<uint8_t>(i < 12u ? 2u + i % 9u : 0x60u + i);
        t.push_back(reg);
        t.push_back(static_cast<uint8_t>(0x80u + t.size()));
    }
    for (uint8_t b : {mt6893_i2c::kAmplifierControl, mt6893_i2c::kAmplifierOn, uint8_t{0xE1}, uint8_t{0x5A}})
        t.push_back(b);
    return t;
}

using mt6893_audio::jack::SimChip;
enum class Fault { None, Pmic, Bus, PmicForGood, BusForGood, Standstill, Forbidden, StuckGain, DeafCodec };

struct Model {
    std::map<uint32_t, uint32_t> regs[kBlocks];
    std::map<uint16_t, uint16_t> codec;
    struct Chip {
        std::map<uint8_t, uint8_t> regs;
        size_t loaded = 0; /* pairs of the settings, in order, since the last "off" */
        bool held = false;
    } chips[2];
    std::vector<uint8_t> settings = made_up();
    uint64_t now = 0, began = 0, began_recording = 0;
    uint32_t ops = 0, fault_at = ~0u, ons = 0, loudest = 0;
    Fault fault = Fault::None;
    bool confirmed = true, tuned = true, forbidden = false;
    jack::Mode mode = jack::Mode::Follow;
    jack::SimChip jack{};
    uint32_t seen_refused = 0,
             seen_unsure = 0; /* so many of the next "seen": not written, or written but not confirmed */
    int jack_reads = -1;      /* not what the chip says */
    std::vector<uint16_t> jack_answers;        /* before that one */
    uint32_t jack_writes = 0, jack_lost = ~0u; /* one write that does not arrive, and nobody says so */
    uint32_t edge[2] = {2, 1}, cycles[2] = {3, 3}, silent_lanes = 0,
             shift = 0;     /* the link: where its counts change, and how far the inverted clock moves that */
    bool recording = false; /* set by a test: from now on nothing may disturb it */
    uint32_t steepest = 0;  /* the largest step down of the gain field */
    bool tampered = false;  /* by a test, at the codec's registers */
    std::function<void()> on_stream; /* when the stream goes on, before the last look at the codec */
    std::string log;

    Model() {
        r(Block::Infra, 0x94) = r(Block::Infra, 0xAC) = ~0u;
        r(Block::Topckgen, 0x80) = 0x83000000u;
        r(Block::Topckgen, 0x90) = 0x00000081u;
        r(Block::Spm, 0x16C) = r(Block::Spm, 0x170) = kIslandSign;
        r(Block::Spm, 0x354) = kIslandOn;
        r(Block::Afe, kAfeGates) = kGateAfe | kGateDownlink | kGateUplink;
        r(Block::Afe, kAfeStreams) = kAfeOn | kDl1On | kVul12On; /* what Linux leaves, too */
        r(Block::Topckgen, kPhaseMeter) = 0x5A5A0000u;
        r(Block::Afe, kGain) = 0xF74F0000u; /* what Linux leaves */
        r(Block::Gpio, 0x4A0) = 0x22345678u;
        r(Block::Pads, kPadDown) = 0xFFFFu;
        codec[0x00D8] = 0x0492; /* the link's pins at another function */
        codec[0x2588] = 0x3AFF;
        codec[0x07A8] = 0xD7FF;
        codec[0x2396] = codec[0x230C] = 0x00FF;
        codec[0x2508] = 0x5443;
        codec[0x2526] = 0x0021;
        codec[0x238E] = 1;
        codec[0x268A] = 0x1403; /* a plug was in */
        codec[0x252C] = 0x1800;
        codec[0x2528] = 0x0070;
        for (Chip &c : chips)
            c.regs[0] = kAmplifierId;
    }
    uint32_t &r(Block b, uint32_t reg) { return regs[static_cast<uint32_t>(b)][reg]; }

    /* The fault strikes at one operation, or from it on. */
    bool strikes(Fault once, Fault for_good) {
        ++ops;
        return (fault == once && ops == fault_at) || (fault == for_good && ops >= fault_at);
    }

    static constexpr uint32_t kIslandSign = 1u << 21, kIslandOn = 0xDu, kIslandHeld = 1u << 4;
    bool island_ready() {
        return (r(Block::Spm, 0x16C) & r(Block::Spm, 0x170) & kIslandSign) != 0u &&
               (r(Block::Spm, 0x354) & 0x111Fu) == kIslandOn && (r(Block::Infra, 0x724) & kIslandHeld) == 0u;
    }
    /* The three clocks of the island. The mux of the audio functions, 0x80, is not one of them. */
    bool island_clocks() {
        return (r(Block::Infra, 0x94) & 1u << 25) == 0u && (r(Block::Infra, 0xAC) & 1u << 4) == 0u &&
               (r(Block::Topckgen, 0x90) & 1u << 7) == 0u;
    }
    bool afe_runs() { return (r(Block::Afe, kAfeGates) & kGateAfe) == 0u; }
    bool amplifier_on() const {
        for (const Chip &c : chips)
            if (auto at = c.regs.find(1); at != c.regs.end() && at->second != 0u) return true;
        return false;
    }

    bool bus_dead() const { return fault == Fault::BusForGood && ops >= fault_at; }

    /* The way to the speakers, from the clocks on. Recording may start and stop beside it, but not touch it. */
    void playing_intact() {
        for (const Expected &w : kPlaying)
            CHECK((codec[w.reg] & w.mask) == w.value);
        CHECK(codec[kCodecGain] == both(at_desk ? kGainSpeakers : kGainInUse) && codec[0x258C] == 0x8133u);
        CHECK((r(Block::Afe, kAfeStreams) & (kAfeOn | kDl1On)) == (kAfeOn | kDl1On));
        CHECK((r(Block::Afe, kAfeGates) & (kGateAfe | kGateDownlink)) == 0u && r(Block::Afe, kAdda) == 1u);
        CHECK((r(Block::Gpio, 0x4A0) >> 24) == 0x11u && (r(Block::Gpio, 0x4B0) & 0xFFu) == 0x11u);
        CHECK((r(Block::Topckgen, 0x80) & 0x83000000u) == 0u);
    }
    void recording_intact() {
        for (const Expected &w : kRecording)
            CHECK((codec[w.reg] & w.mask) == w.value);
        CHECK((codec[0x230C] & 6u) == 0u && codec[0x2536] == 1u && (codec[0x25A2] & 0x10u) == 0u);
        CHECK((codec[0x07A8] & 0x2000u) != 0u && (codec[0x23E4] & kLoop) == 0u);
        CHECK((r(Block::Afe, kAfeStreams) & (kAfeOn | kVul12On)) == (kAfeOn | kVul12On));
        CHECK((r(Block::Afe, kAfeGates) & (kGateAfe | kGateUplink)) == 0u && r(Block::Afe, kAdda) == 1u);
        CHECK(r(Block::Afe, kUplink) == (kUplinkValue | 1u) && r(Block::Afe, kReceiver) == kReceiverOn);
        CHECK((r(Block::Gpio, 0x4A0) >> 24) == 0x11u && (r(Block::Gpio, 0x4B0) & 0xFF00u) == 0x1100u);
        CHECK((r(Block::Topckgen, 0x80) & 0x83000000u) == 0u);
    }

    /* What must hold at every moment after open(). */
    void watch() {
        if (amplifier_on() && !bus_dead()) playing_intact();
        if (recording) recording_intact();
        const uint32_t field = r(Block::Afe, kGain) >> 16;
        if (amplifier_on()) {
            CHECK(field <= (at_desk ? kGainFieldSpeakers : kGainFieldMax) && !held);
            const uint32_t left = codec[kCodecGain] & 31u, right = codec[kCodecGain] >> 7 & 31u;
            CHECK(left >= (at_desk ? kGainSpeakers : kGainInUse) && right == left);
            loudest = field > loudest ? field : loudest;
        } else if (at_desk && field != 0u &&
                   codec[kCodecGain] !=
                       0u) { /* headphones: theirs, never the speakers'. 0: what Linux left */
            CHECK((codec[kCodecGain] & 31u) >= kGainInUse ||
                  (louder && held && codec[kCodecGain] == both(kGainLoud)));
        }
        CHECK((codec[0x07A8] | 0x2000u) == 0xF7FFu); /* the crystal's other users */
        CHECK((r(Block::Topckgen, kPhaseMeter) >> 16) == 0x5A5Au);
    }

    static constexpr uint16_t kLoop = 0x8080u;

    uint32_t recorded() {
        const uint32_t start = r(Block::Afe, kVul12Start), size = r(Block::Afe, kVul12End) + 1u - start;
        if ((r(Block::Afe, kAfeStreams) & kVul12On) == 0u || now < began_recording + 700u) return 0u;
        return start +
               static_cast<uint32_t>((now - began_recording - 700u) * 48u * 8u / 1000u / 64u * 64u % size);
    }

    /* The meter of the link's phases, while the test pattern really arrives. */
    uint32_t phase_counts() {
        if ((r(Block::Topckgen, kPhaseMeter) & 0xFFFFu) != (kPhaseMeterSetup | kPhaseMeterRun)) return 0u;
        CHECK((codec[0x23E4] & kLoop) == kLoop && (codec[0x23E8] & 0xFF00u) == 0x3900u);
        CHECK(r(Block::Afe, kReceiver) == kReceiverOn && r(Block::Gpio, 0x4B0) % 0x10000u == 0x1111u);
        CHECK((codec[0x230C] & 0x66u) == 0u && (codec[0x07A8] & 0x2000u) != 0u);
        if ((codec[0x00D8] & 0x0FFFu) != 0x0249u || (codec[0x00DE] & 7u) != 1u)
            return 0u; /* the power chip's end is not open */
        uint32_t out = 0u;
        const uint32_t inverted = (r(Block::Afe, kLink) & kLinkCalibrated) != 0u ? shift : 0u;
        for (uint32_t lane = 0; lane < 2; ++lane) {
            const uint32_t phase = codec[0x23E4] >> (8 * lane) & 0x7Fu;
            if (silent_lanes >> lane & 1u) continue;
            out |= 1u << (28 + lane) | (cycles[lane] + (phase >= edge[lane] + inverted)) << (4 * lane);
        }
        return out;
    }

    uint32_t position() {
        const uint32_t start = r(Block::Afe, kDl1Start), size = r(Block::Afe, kDl1End) + 1u - start;
        if ((r(Block::Afe, kAfeStreams) & (kAfeOn | kDl1On)) != (kAfeOn | kDl1On) || now < began + 700u)
            return 0u;
        const uint64_t bytes = (now - began - 700u) * 48u * 8u / 1000u;
        return start + static_cast<uint32_t>(bytes / 64u * 64u % size);
    }

    uint32_t read(Block b, uint32_t reg) {
        if (b == Block::Afe) {
            CHECK(island_ready() && island_clocks());
            CHECK(reg == kAfeGates || afe_runs());
            if (reg == kDl1Position) {
                if (fault == Fault::Standstill && now >= fault_at) return r(b, kDl1Start) + 128u;
                return position();
            }
            if (reg == kGain && fault == Fault::StuckGain && now >= fault_at) return 0xF74F0000u;
            if (reg == kVul12Position) {
                if (fault == Fault::Standstill && now >= fault_at) return r(b, kVul12Start) + 128u;
                return recorded();
            }
            if (reg == 0x380u) return recorded() != 0u ? r(b, kVul12StartHigh) : 0u; /* its upper half */
            if (reg == kAfeState) return r(b, kAfeStreams) & 1u;
        }
        if (b == Block::Topckgen && reg == kPhaseCounts) return phase_counts();
        return r(b, reg);
    }
    void write(Block b, uint32_t reg, uint32_t v) {
        ++ops;
        if (b == Block::Afe) {
            CHECK(island_ready() && island_clocks() && (reg == kAfeGates || afe_runs()));
            CHECK(afe_write_allowed(reg, v) || (louder && afe_write_loud(reg, v)) ||
                  (at_desk && afe_write_speakers(reg, v)));
            if (reg == kAfeStreams && (v & ~r(b, reg) & kVul12On)) {
                began_recording = now;
                CHECK((r(b, kAfeGates) & kGateUplink) == 0u && r(b, kO21Sources) == 8u &&
                      r(b, kO22Sources) == 8u);
            }
            if (reg == kAfeStreams && (v & ~r(b, reg) & kDl1On)) {
                began = now;
                CHECK((r(b, kAfeGates) & kGateDownlink) == 0u && (r(b, kGain) == 0u));
                if (on_stream) on_stream();
            }
        }
        if (b == Block::Afe && reg == kGain && v < r(b, reg))
            steepest = std::max(steepest, (r(b, reg) - v) >> 16);
        if (b == Block::Infra) {
            CHECK((reg == 0x8C && v == 1u << 25) || (reg == 0xA8 && v == 1u << 4) ||
                  (reg == 0x718 && v == kIslandHeld && (r(Block::Spm, 0x354) & 0x111Fu) == kIslandOn));
            if (reg != 0x718)
                r(b, reg == 0x8C ? 0x94 : 0xAC) &= ~v;
            else if (island_deaf != 3u)
                r(b, 0x724) &= ~v;
        } else if (b == Block::Topckgen) {
            if (reg == 0x88 || reg == 0x98)
                r(b, reg - 8) &= ~v;
            else if (reg == 0x84)
                r(b, 0x80) |= v;
            else if (reg == kPhaseMeter)
                r(b, reg) = v;
            else
                CHECK(reg == 8 && (v == 1 || v == 2));
        } else if (b == Block::Gpio) {
            CHECK(reg % 16 == kPinSet || reg % 16 == kPinClear);
            if (reg % 16 == kPinSet)
                r(b, reg - kPinSet) |= v;
            else
                r(b, reg - kPinClear) &= ~v;
            CHECK((r(b, 0x4A0) & 0x00FFFFFFu) == 0x00345678u); /* other pins */
        } else {
            if (b == Block::Spm) return island_write(reg, v);
            r(b, reg) = v;
        }
        watch();
    }

    /* The audio block's power island, off after the first bootloader. Whatever the order, what has to be true before a step is: the clocks
     * run; both switches have closed before the isolation ends; that has ended and the clock is on before the reset ends. Nothing goes
     * back toward off, and nothing is written while the island is on. */
    uint32_t island_deaf = 0u, island_writes = 0u; /* 1: no power, 2: no memory, 3: stays held back */
    bool unlocked = false;
    void island_off(bool held_back) {
        r(Block::Spm, 0x16C) = r(Block::Spm, 0x170) = 0xFFFFFFFFu & ~kIslandSign;
        r(Block::Spm, 0x354) = 0x1112u;
        r(Block::Infra, 0x724) = 3u | (held_back ? kIslandHeld : 0u);
    }
    void island_write(uint32_t reg, uint32_t v) {
        CHECK(island_clocks() && !island_ready());
        ++island_writes;
        if (reg == 0u) {
            CHECK(v == 0x0B160001u);
            unlocked = true;
            return;
        }
        uint32_t &control = r(Block::Spm, 0x354);
        const uint32_t up = v & ~control, down = control & ~v;
        CHECK(reg == 0x354u && unlocked && (up & ~0x0Du) == 0u && (down & ~0x0112u) == 0u);
        const bool powered = (r(Block::Spm, 0x16C) & r(Block::Spm, 0x170) & kIslandSign) != 0u;
        CHECK((down & 2u) == 0u || powered);
        CHECK((up & 1u) == 0u || (powered && (control & 0x12u) == 0u));
        control = v;
        if (island_deaf != 1u) {
            if ((control & 4u) != 0u) r(Block::Spm, 0x16C) |= kIslandSign;
            if ((control & 8u) != 0u) r(Block::Spm, 0x170) |= kIslandSign;
        }
        if ((control & 0x100u) == 0u && powered && island_deaf != 2u) control &= ~0x1000u;
    }

    bool pmic(uint16_t reg, uint16_t mask, uint16_t value) {
        /* A cut keeps the buffer's other bits when it opens the inputs. If those are odd, which only a test can do, the list refuses that
         * write. The gain is at its lowest by then, and the next write takes the whole buffer off. */
        if (tampered && reg == kCodecCore && !mt6893_pmic::write_allowed(reg, mask, value)) {
            CHECK((value & 0x0F00u) == 0u && codec[kCodecGain] == both(31u));
            return false;
        }
        const bool lower = (value & 31u) > (codec[kCodecGain] &
                                            31u); /* always fine, also when an amplifier does not answer */
        if ((louder || at_desk) && mt6893_pmic::loud_headphones_write(reg, mask, value))
            CHECK(!mt6893_pmic::write_allowed(reg, mask, value) && (!amplifier_on() || lower) &&
                  ((louder && (held || mode == jack::Mode::Headphones)) ||
                   (at_desk && mt6893_pmic::loud_speakers_write(reg, mask, value))) &&
                  (r(Block::Afe, kGain) == 0u || mode == jack::Mode::Headphones));
        else
            CHECK(mt6893_pmic::audio_write(reg, mask, value) != mt6893_pmic::jack_write(reg, mask, value) &&
                  mt6893_pmic::write_allowed(reg, mask, value));
        if (strikes(Fault::Pmic, Fault::PmicForGood)) return false;
        if (reg == 0x2588 && fault == Fault::DeafCodec) return true;
        /* The amplifiers must not hear the codec go on or off: watch(). If they no longer answer, it is cut off from them
         * first. */
        if (amplifier_on() && bus_dead())
            CHECK((reg == kCodecGain && value == both(31u)) ||
                  (reg == kCodecCore && (value & 0x0F00u) == 0u && codec[kCodecGain] == both(31u)) ||
                  (codec[kCodecCore] & 0x0F00u) == 0u);
        if (mt6893_pmic::jack_write(reg, mask, value)) {
            CHECK(mode != jack::Mode::Ignore);
            if (jack_writes++ == jack_lost) return true;
        }
        const bool seen = reg == 0x26AC && value == 0x0500;
        if (seen && seen_refused != 0u) return --seen_refused, false;
        if (reg == 0x00DA || reg == 0x00E0 ||
            reg == 0x00E6) { /* they set and clear bits of the register before them */
            codec[static_cast<uint16_t>(reg - 2)] |= value;
        } else if (reg == 0x00DC || reg == 0x00E2 || reg == 0x00E8) {
            codec[static_cast<uint16_t>(reg - 4)] &= static_cast<uint16_t>(~value);
        } else {
            codec[reg] = static_cast<uint16_t>((codec[reg] & ~mask) | value);
        }
        jack.written(reg, codec[reg]);
        if (reg == 0x1C9A) codec[0x1C9E] = value;
        watch();
        if (seen && seen_unsure != 0u) return --seen_unsure, false;
        return true;
    }
    bool pmic_read(uint16_t reg, uint16_t &value) {
        if (strikes(Fault::Pmic, Fault::PmicForGood)) return false;
        value = jack.read(reg, codec[reg]);
        if (reg == mt6893_audio::jack::kStateRegister) {
            CHECK(mode != jack::Mode::Ignore);
            if (jack_reads >= 0) value = static_cast<uint16_t>(jack_reads);
            if (!jack_answers.empty()) {
                value = jack_answers.front();
                jack_answers.erase(jack_answers.begin());
            }
        }
        return true;
    }

    bool amplifiers_ready() { return confirmed; }
    bool amplifiers_off() {
        bool good = true;
        for (Chip &c : chips) {
            CHECK(!c.held);
            if (fault == Fault::BusForGood && ops >= fault_at)
                good = false;
            else
                c.regs[1] = 0, c.loaded = 0;
        }
        return good;
    }
    const uint8_t *tuning() { return tuned ? settings.data() : nullptr; }
    uint32_t word_mode() { return kDl1WordTop; }
    jack::Mode jack_mode() { return mode; }
    bool louder = false;
    bool loud() { return louder; }
    bool at_desk = false, held = false;
    bool desktop() { return at_desk; }
    bool loud_plug(bool on) { /* mt6893_pmic::end_loud_headphones() */
        if (on) return held = true, amplifiers_off();
        uint16_t now = 0;
        if (!pmic_read(kCodecGain, now) || (now & 31u) < 18u || (now >> 7 & 31u) < 18u) return false;
        return held = false, true;
    }
    uint32_t field_wall = kGainFieldMax;
    uint32_t wall() { return field_wall; }
    std::function<bool()> ends = [] { return false; };
    bool ending() { return ends(); }
    void wait_us(uint32_t us) { now += us; }
    uint64_t now_us() const { return now; }
    void say(const char *what) { log += std::string(what) + "\n"; }
    void say(const char *what, uint32_t reg, uint32_t value) {
        char line[160];
        std::snprintf(line, sizeof(line), "%s: %#x %#x\n", what, reg, value);
        log += line;
    }
    void say_jack(uint16_t state, uint16_t, uint16_t, uint16_t, uint16_t, uint32_t) {
        say("the jack", 0x26BC, state);
    }
    bool logged(const char *what) const { return log.find(what) != std::string::npos; }

    class Amplifier {
      public:
        Amplifier(Model &m, uint8_t address) : m_(m), c_(m.chips[address == 0x5A]) {
            CHECK(!m.chips[0].held && !m.chips[1].held); /* one bus */
            c_.held = true;
        }
        ~Amplifier() { c_.held = false; }
        bool read(uint8_t reg, uint8_t &value) {
            if (failed()) return false;
            value = c_.regs[reg];
            return true;
        }
        bool write(uint8_t reg, uint8_t value) {
            const uint8_t data[2] = {reg, value};
            const uint8_t *t = m_.settings.data();
            CHECK((reg == 1 && value == 0) || (mt6893_i2c::amplifier_write(t, 0x58, data, 2) && !m_.held));
            if (failed() ||
                (m_.fault == Fault::Forbidden && m_.ops >= m_.fault_at && !(reg == 1 && value == 0)))
                return false;
            if (reg == 1 && value == 0)
                c_.loaded = 0;
            else {
                CHECK(t[2 * c_.loaded] == reg && t[2 * c_.loaded + 1] == value); /* in order, none left out */
                ++c_.loaded;
            }
            if (reg == 1 && value != 0) go_on();
            c_.regs[reg] = value;
            m_.watch();
            return true;
        }

      private:
        bool failed() { return m_.strikes(Fault::Bus, Fault::BusForGood); }
        void go_on() {
            ++m_.ons;
            CHECK(c_.loaded == mt6893_i2c::kTuningPairs - 1u);
            CHECK(m_.position() != 0u && m_.r(Block::Afe, kGain) == 0u);
            CHECK(m_.r(Block::Afe, kDownlink) == (kDownlinkValue | 1u) && m_.r(Block::Afe, kAdda) == 1u);
            CHECK(m_.r(Block::Afe, kO3Sources) == 0x20u && m_.r(Block::Afe, kO4Sources) == 0x40u);
            CHECK((m_.r(Block::Gpio, 0x4A0) >> 24) == 0x11u && (m_.r(Block::Gpio, 0x4B0) & 0xFFu) == 0x11u);
            m_.playing_intact();
        }
        Model &m_;
        Chip &c_;
    };
};

struct Player : Front<Model>, Path<Model> {
    explicit Player(Model &m) : Front<Model>(m), Path<Model>(m, static_cast<Front<Model> &>(*this)) {}
    using Path<Model>::rest;
    Front<Model> &front() { return *this; }
};

static void silent(Model &m) {
    if (!(m.fault == Fault::BusForGood && m.ops >= m.fault_at)) CHECK(!m.amplifier_on());
    CHECK((m.r(Block::Afe, kGain) >> 16) == 0u && (m.r(Block::Afe, kAfeStreams) & ~kAfeOn) == 0u);
}
static void asleep(Model &m) {
    silent(m);
    CHECK((m.r(Block::Afe, kAfeGates) & (kGateAfe | kGateDownlink)) == (kGateAfe | kGateDownlink));
    CHECK((m.r(Block::Topckgen, 0x80) & 1u << 31) != 0u && (m.r(Block::Gpio, 0x4B0) & 0xFFFFu) == 0u);
    CHECK((m.r(Block::Gpio, 0x4A0) >> 24) == 0x11u || (m.r(Block::Gpio, 0x4A0) >> 24) == 0x22u);
}
static void codec_off(Model &m) {
    CHECK(m.codec[0x2588] == 0x3000u && m.codec[0x258A] == 0u && m.codec[kCodecGain] == 0x0F9Fu);
    CHECK((m.codec[0x07A8] & 0x2000u) == 0u && (m.codec[0x25A4] & 0x15u) == 0u &&
          (m.codec[0x230C] & 0x66u) == 0x66u);
    CHECK((m.codec[0x2396] & 0xC5u) == 0xC5u && (m.codec[0x258C] & 0x7000u) == 0u &&
          m.codec[0x24DE] == 0xC800u);
}

static void plays() {
    Model m;
    Player path(m);
    CHECK(!path.start(kRing, kRingBytes)); /* not opened */
    CHECK(path.open());
    asleep(m);
    codec_off(m);
    for (int round = 0; round < 3; ++round) {
        const uint64_t before = m.now;
        CHECK(path.start(kRing, kRingBytes) && path.running() && m.amplifier_on());
        CHECK(!path.start(kRing, kRingBytes));                    /* once */
        CHECK(m.now - before < (round == 1 ? 320000u : 360000u)); /* the codec was still on */
        CHECK(m.ons == 2u * static_cast<uint32_t>(round + 1));
        uint32_t level = 0u, at = 0u, last = 0u;
        for (int i = 0; i < 100; ++i) {
            m.wait_us(10000u);
            CHECK(path.tick() && path.level() >= level && path.level() - level <= kGainFieldMax / kRampSteps);
            CHECK(path.position(at) && at != last && at < kRingBytes);
            level = path.level();
            last = at;
        }
        CHECK(level == kGainFieldMax && m.loudest == kGainFieldMax);
        m.steepest = 0u;
        path.stop();
        silent(m);
        CHECK(m.steepest != 0u && m.steepest <= kGainFieldMax / kRampSteps); /* no click */
        CHECK(path.codec_on() && !path.running());
        path.stop(); /* twice does no harm */
        if (round == 0) continue;
        path.rest();
        asleep(m);
        codec_off(m);
        path.rest();
    }
    CHECK(!path.failed() && m.log.empty());
}

static void refuses() {
    for (const auto &[ring, bytes] : {std::pair{kRing + 8u, kRingBytes},
                                      {kRing, 0u},
                                      {kRing, 24u},
                                      {1ull << 34, kRingBytes},
                                      {0xFFFFF000ull, kRingBytes}}) {
        Model m;
        Player path(m);
        CHECK(path.open() && !path.start(ring, bytes) && path.failed());
        asleep(m);
    }
    { /* the safety layer has not switched the amplifiers off */
        Model m;
        m.confirmed = false;
        Player path(m);
        CHECK(!path.open() && !path.start(kRing, kRingBytes) && m.ops == 0u);
    }
    { /* no settings */
        Model m;
        m.tuned = false;
        Player path(m);
        CHECK(path.open() && !path.start(kRing, kRingBytes) && m.ons == 0u);
        asleep(m);
    }
    { /* after Linux the island is on, and nothing is written to it, however often somebody asks */
        Model m;
        Player path(m);
        CHECK(path.open() && path.start(kRing, kRingBytes) && m.island_writes == 0u &&
              !m.logged("power island"));
    }
    for (const bool held_back : {false, true}) { /* the island is off: switched on first, once */
        Model m;
        m.island_off(held_back);
        Player path(m);
        CHECK(path.open() && path.start(kRing, kRingBytes) && m.island_ready());
        CHECK(m.logged("the power island was off: 0x354 0x1112") && m.logged("the power island is on"));
        const uint32_t writes = m.island_writes;
        path.stop();
        path.rest();
        CHECK(path.start(kRing, kRingBytes) && m.island_writes == writes);
    }
    /* A step gets no answer: an end within 100 ms, and not one access to the AFE, which the model would refuse. */
    for (const bool held_back : {false, true})
        for (uint32_t deaf = 1u; deaf <= 3u; ++deaf) {
            if (deaf == 3u && !held_back) continue;
            Model m;
            m.island_off(held_back);
            m.island_deaf = deaf;
            Player path(m);
            const uint64_t before = m.now;
            CHECK(!path.open() && m.now - before < 100000u && !m.logged("the power island is on"));
            CHECK(((m.r(Block::Infra, 0x724) & Model::kIslandHeld) != 0u) == held_back);
            CHECK(m.logged(deaf == 1u   ? "does not come up"
                           : deaf == 2u ? "memory does not come up"
                                        : "stays cut off from the bus"));
        }
    { /* another chip, or none, on the bus */
        Model m;
        m.chips[1].regs[0] = 0x75u;
        Player path(m);
        CHECK(path.open() && !path.start(kRing, kRingBytes) && m.ons == 0u);
        asleep(m);
    }
}

/* One operation fails, or all from one on: at every place in the whole life of the driver. */
static void faults() {
    uint32_t total = 0;
    for (const Fault fault :
         {Fault::None, Fault::Pmic, Fault::Bus, Fault::PmicForGood, Fault::BusForGood, Fault::Forbidden}) {
        uint32_t stopped = 0;
        for (uint32_t at = 1;; ++at) {
            Model m;
            m.fault = fault;
            m.fault_at = at;
            Player path(m);
            const bool opened = path.open();
            const bool started = opened && path.start(kRing, kRingBytes);
            if (!started) {
                ++stopped;
                if (opened) asleep(m);
                silent(m);
                CHECK(!path.running() && !m.log.empty());
                if (opened && (fault == Fault::Pmic || fault == Fault::Bus)) { /* it was one hiccup */
                    CHECK(path.start(kRing, kRingBytes));
                    path.quick_stop();
                    silent(m);
                }
            } else {
                for (int i = 0; i < 10; ++i) {
                    m.wait_us(10000u);
                    CHECK(path.tick());
                }
                path.stop();
                silent(m);
                path.rest();
                asleep(m);
            }
            total = m.ops;
            if (fault == Fault::None || at > total) break;
        }
        CHECK(fault == Fault::None ? stopped == 0u : stopped > 30u);
    }
}

static void while_playing() {
    const Fault kinds[] = {Fault::Standstill, Fault::StuckGain};
    for (const Fault fault : kinds)
        for (uint32_t after = 0; after < 100000u; after += 7000u) {
            Model m;
            Player path(m);
            CHECK(path.open() && path.start(kRing, kRingBytes));
            m.fault = fault;
            m.fault_at = static_cast<uint32_t>(m.now) + after;
            int ticks = 0;
            while (path.tick()) {
                m.wait_us(10000u);
                CHECK(++ticks < 20);
            }
            CHECK(path.failed() && !path.running());
            asleep(m);
            CHECK(!path.tick());
            m.fault = Fault::None;
            CHECK(path.start(kRing, kRingBytes) && !path.failed());
        }
    Model m; /* writes to the codec's core vanish */
    Player path(m);
    CHECK(path.open());
    m.fault = Fault::DeafCodec;
    CHECK(!path.start(kRing, kRingBytes) && m.ons == 0u);
    asleep(m);
}

/* Runs `ticks` ticks of 10 ms and counts those that end with the speakers on. */
static uint32_t speaking(Model &m, Player &path, uint32_t ticks) {
    uint32_t on = 0;
    for (uint32_t i = 0; i < ticks; ++i) {
        m.wait_us(10000u);
        CHECK(path.tick() && path.speaking() == m.amplifier_on());
        uint32_t amplifiers = 1u;
        CHECK(path.amplifiers(amplifiers) && amplifiers == (path.speaking() ? 0x0707u : 0u));
        on += m.amplifier_on();
    }
    return on;
}

/* The codec is cut: muted, and its inputs open. */
static bool cut(Model &m) {
    return m.codec[kCodecGain] == both(31u) && (m.codec[kCodecCore] & 0x0F00u) == 0u;
}

/* What joins the driver and mt6359_playback.hpp, where a mistake would be loud. */
static void joints() {
    /* Any one setting of the chain changes after the codec went on and before the amplifiers: they stay off. */
    for (const bool desk : {false, true}) {
        std::vector<Expected> rows(std::begin(kPlaying), std::end(kPlaying));
        rows.push_back({kCodecGain, 0x0F9F, 0});
        for (const Expected &row : rows)
            for (uint32_t bit = 0; bit < 16; ++bit) {
                if ((row.mask >> bit & 1u) == 0u) continue;
                Model m;
                m.at_desk = desk;
                Player path(m);
                CHECK(path.open());
                m.on_stream = [&] {
                    m.tampered = true;
                    m.codec[row.reg] ^= static_cast<uint16_t>(1u << bit);
                };
                CHECK(!path.start(kRing, kRingBytes) && m.ons == 0u && path.failed() && cut(m));
                CHECK(m.logged("the codec is not as written"));
                m.on_stream = nullptr;
                CHECK(path.start(kRing, kRingBytes) && path.speaking()); /* from the start again */
            }
    }
    { /* a stop, and an amplifier does not answer: the codec is cut off from it, and the next start is refused */
        Model m;
        Player path(m);
        CHECK(path.open() && path.start(kRing, kRingBytes) && speaking(m, path, 50) == 50u);
        m.fault = Fault::BusForGood;
        m.fault_at = m.ops;
        path.stop();
        CHECK(cut(m) && !path.codec_on() && m.logged("not confirmed off: cutting the codec"));
        CHECK(!path.start(kRing, kRingBytes) && cut(m));
    }
    { /* any other failure cuts it, too */
        Model m;
        Player path(m);
        CHECK(path.open() && path.start(kRing, kRingBytes) && speaking(m, path, 50) == 50u);
        m.fault = Fault::StuckGain;
        m.fault_at = static_cast<uint32_t>(m.now);
        CHECK(!path.tick() && cut(m) && !path.codec_on());
        codec_off(m);
    }
    { /* the same while the microphone records, which goes on */
        Model m;
        Player path(m);
        Recording<Model> mic(m, path.front());
        CHECK(path.open() && mic.open() && mic.start(kRing + 0x100000u, kRingBytes));
        m.recording = true;
        CHECK(path.start(kRing, kRingBytes) && speaking(m, path, 20) == 20u);
        m.fault = Fault::StuckGain;
        m.fault_at = static_cast<uint32_t>(m.now);
        CHECK(!path.tick() && cut(m));
        m.fault = Fault::None;
        m.wait_us(10000u);
        CHECK(mic.tick() && path.start(kRing, kRingBytes) && mic.tick());
        m.recording = false;
    }
    /* The buffer goes from the speakers' gain to the headphones', and one access fails: silence, then the right gain and sound. */
    uint32_t struck = 0;
    for (uint32_t at = 1;; ++at) {
        Model m;
        m.at_desk = true;
        Player path(m);
        CHECK(path.open() && path.start(kRing, kRingBytes) && speaking(m, path, 60) == 60u);
        m.jack.plug(true);
        CHECK(speaking(m, path, 1) == 0u && m.codec[kCodecGain] == both(kGainSpeakers));
        m.fault = Fault::Pmic;
        m.fault_at = m.ops + at;
        CHECK(speaking(m, path, 1) == 0u);
        const bool hit = m.ops >= m.fault_at;
        CHECK(cut(m) || m.codec[kCodecGain] == both(kGainInUse));
        struck += cut(m);
        CHECK(speaking(m, path, 100) == 0u && path.level() == kGainFieldMax);
        CHECK(m.codec[kCodecGain] == both(kGainInUse) && m.codec[kCodecCore] == 0x3AFFu);
        if (!hit) break;
    }
    CHECK(struck > 5u);
    { /* the jack is not clear, sound comes at the lower gain, and then it is a plug: up in silence only */
        Model m;
        m.at_desk = m.louder = true;
        m.jack_reads = 0x0040;
        Player path(m);
        CHECK(path.open() && path.start(kRing, kRingBytes));
        CHECK(speaking(m, path, 100) == 0u && path.level() == kGainFieldMax);
        m.jack = SimChip(true);
        m.jack_reads = -1;
        CHECK(speaking(m, path, 100) == 0u && path.level() == kGainFieldLoud);
    }
}

static void limits() {
    for (uint32_t gain = 0; gain < 0x10000u; ++gain) {
        CHECK(afe_write_allowed(kGain, gain << 16) == (gain <= 8000u));
        CHECK(!afe_write_allowed(kGain, gain << 16 | 1u));
        CHECK(afe_write_speakers(kGain, gain << 16) == (gain <= 63311u) &&
              !afe_write_speakers(kGain, gain << 16 | 1u));
        CHECK(afe_write_loud(kGain, gain << 16) == (gain <= 63311u) &&
              !afe_write_loud(kGain, gain << 16 | 1u));
    }
    for (uint32_t gain = 0; gain < 0x10000u;
         ++gain) /* the speakers' test: up to its wall, and no other wall than those three */
        for (const uint32_t wall : {8000u, 16000u, 32768u, 40000u, 63311u})
            CHECK(afe_write_test(kGain, gain << 16, wall) == (wall <= 32768u && gain <= wall) &&
                  !afe_write_test(kGain, gain << 16 | 1u, wall));
    CHECK(!afe_write_test(kDownlink, 0u, 32768u));
    CHECK(!afe_write_loud(kDownlink, kDownlinkValue & ~2u) && !afe_write_loud(0x260u, 0u));
    CHECK(!afe_write_allowed(kDownlink, kDownlinkValue & ~2u)); /* no gain stage */
    for (uint32_t value = 0; value < 0x10000u;
         ++value) { /* both sides the same, -1 to -9 dB, and only that register */
        const uint32_t left = value & 31u;
        const auto v = static_cast<uint16_t>(value);
        CHECK(mt6893_pmic::loud_headphones_write(kCodecGain, kCodecGainMask, v) ==
              (left >= 9u && left < 18u && value == (left << 7 | left)));
        CHECK(!mt6893_pmic::loud_headphones_write(kCodecCore, kCodecGainMask, v) &&
              !mt6893_pmic::loud_headphones_write(kCodecGain, 0xFFFFu, v));
    }
    for (const uint32_t reg : {0x1F0u, 0x190u, 0x194u}) /* tone generator, third DAC */
        for (const uint32_t v : {0u, 1u, ~0u})
            CHECK(!afe_write_allowed(reg, v));
    /* The settings: exactly these pairs, for these two chips. */
    const std::vector<uint8_t> t = made_up();
    uint32_t allowed = 0;
    for (uint32_t address = 0; address < 128; ++address)
        for (uint32_t v = 0; v < 0x10000u; ++v) {
            const uint8_t data[2] = {static_cast<uint8_t>(v >> 8), static_cast<uint8_t>(v)};
            CHECK(!mt6893_i2c::amplifier_write(nullptr, static_cast<uint8_t>(address), data, 2));
            CHECK(!mt6893_i2c::amplifier_write(t.data(), static_cast<uint8_t>(address), data, 1));
            allowed += mt6893_i2c::amplifier_write(t.data(), static_cast<uint8_t>(address), data, 2);
        }
    CHECK(allowed == 2u * mt6893_i2c::kTuningPairs);
}

/* What mt6893_pmic.hpp lets through to the codec, whoever asks: every value under the masks that could do harm. */
static void lists() {
    const auto passes = [](uint32_t reg, uint32_t mask, uint32_t value) {
        return (value & ~mask) == 0u &&
               mt6893_pmic::write_allowed(static_cast<uint16_t>(reg), static_cast<uint16_t>(mask),
                                          static_cast<uint16_t>(value));
    };
    for (uint32_t v = 0; v < 0x10000u; ++v) {
        const uint32_t left = v & 31u;
        const bool quiet = left >= 18u && v == (left << 7 | left); /* both sides alike, -10 dB or less */
        for (const uint32_t mask : {0xFFFFu, 0x0F9Fu, 0x001Fu, 0x0F80u, 0x000Fu, 0x0010u, 0x7FFFu})
            CHECK(passes(0x260C, mask, v) == (quiet && (mask == 0xFFFFu || mask == 0x0F9Fu)));
        /* The buffer: always without its protection, an input only on a buffer that is wholly on, both sides at once. */
        const uint32_t inputs = v & 0x0F00u;
        CHECK(!passes(0x2588, 0xFFFF, v) ||
              ((v & 0xF000u) == 0x3000u && (v & 3u) == (v >> 2 & 3u) && (inputs == 0u || v == 0x3AFFu)));
        CHECK(!passes(0x2588, 0x0F00, v) && !passes(0x2588, 0x3000, v) && !passes(0x2588, 0x00FF, v));
        CHECK(!passes(0x258A, 0xFFFF, v) || ((v >> 8 & 7u) == (v >> 12 & 7u) && (v & 0x8800u) == 0u));
        CHECK(!passes(0x259A, 0xFFFF, v) || (v & 0x01FFu) == 0u);
        CHECK(passes(0x239E, 0xFFFF, v) == (v == 0u || v == 2u || v == 3u || v == 0xBu));
        CHECK(passes(0x2524, 0xFFFF, v) == (v == 4u));
        CHECK(passes(0x2526, 0xFFFF, v) == (v == 0u || v == 0x20u || v == 0x21u));
        CHECK(passes(0x2334, 0xFFFF, v) == (v == 0x60u));
        for (const uint32_t reg :
             {0x07A8u, 0x230Cu, 0x2396u, 0x1C9Au, 0x2508u, 0x2528u, 0x268Au, 0x26ACu, 0x2320u})
            CHECK(!passes(reg, 0xFFFF, v)); /* shared with others: never whole */
        CHECK(!passes(0x07A8, v, v) || v == 0x2000u);
        CHECK(!passes(0x2528, v, 0u) || (v & ~0x0070u) == 0u); /* a headset's microphone gets no supply, */
        CHECK(!passes(0x2528, v, v) || (v & 1u) == 0u);
        CHECK(!passes(0x2508, 0x0700, v) || v == 0x0400u); /* ours gets 24 dB and no other input */
        CHECK(!passes(0x2508, 0x00C0, v) || v == 0x0040u);
    }
    for (const uint32_t mask : {1u, 2u, 3u})
        for (uint32_t v = 1; v < 4u; ++v)
            CHECK(!passes(0x2394, mask, v & mask) || (v & mask) == 0u); /* no test tone */
    CHECK(passes(0x1C9A, 1, 1) && !passes(0x1C9A, 1, 0));
    /* No part of a field by itself, even with the right value: the rest of it could stand at anything. */
    CHECK(passes(0x2508, 0x77C0, 0x4440) && !passes(0x2508, 0x0040, 0x0040) &&
          !passes(0x2508, 0x0400, 0x0400));
    CHECK(!passes(0x259E, 0x0080, 0x0080) && !passes(0x268C, 0x0067, 0x0067) &&
          !passes(0x26AC, 0x1000, 0x1000));
    for (uint32_t reg = 0; reg < 0x2800u; ++reg) /* registers that nobody has asked for */
        if (reg % 2u != 0u || reg == 0x2586u || reg == 0x258Eu || reg == 0x2592u || reg == 0x2596u ||
            reg == 0x260Au || reg == 0x260Eu || reg == 0x2610u)
            for (const uint32_t v : {0u, 1u, 0xFFFFu})
                CHECK(!passes(reg, 0xFFFF, v));
}

static void headphones() {
    { /* there from the start, taken out, put in again */
        Model m;
        m.jack = SimChip(true);
        Player path(m);
        CHECK(path.open() && path.start(kRing, kRingBytes) && !path.speaking());
        CHECK(speaking(m, path, 200) == 0u && path.level() == kGainFieldMax && m.ons == 0u);
        m.jack.plug(false);
        CHECK(speaking(m, path, kEmptyTicks + 4u) == 0u); /* it may be a bad contact */
        CHECK(speaking(m, path, 90) > 30u && path.level() == kGainFieldMax && m.ons == 2u);
        m.jack.plug(true);
        m.wait_us(10000u);
        CHECK(path.tick() && !m.amplifier_on() &&
              path.level() == 0u); /* at once, then the sound comes back */
        CHECK(speaking(m, path, 5) == 0u && path.level() == kGainFieldMax);
        for (int i = 0; i < 20; ++i) { /* a contact that comes and goes */
            m.jack.plug(false);
            CHECK(speaking(m, path, kEmptyTicks - 2u) == 0u);
            m.jack.plug(true);
            CHECK(speaking(m, path, 1) == 0u);
        }
        path.stop();
        path.rest();
        asleep(m);
        codec_off(m);
    }
    for (const uint16_t unclear : {uint16_t{0x0040}, uint16_t{0x0080}, uint16_t{0xFFFF}}) {
        Model m;
        Player path(m);
        CHECK(path.open() && path.start(kRing, kRingBytes) && speaking(m, path, 10) == 10u);
        m.jack_reads = unclear;
        CHECK(speaking(m, path, 200) == 0u);
        CHECK(m.logged("the jack is not clear") && !m.logged("headphones:"));
    }
    { /* the power chip does not answer any more */
        Model m;
        Player path(m);
        CHECK(path.open() && path.start(kRing, kRingBytes) && speaking(m, path, 10) == 10u);
        m.fault = Fault::PmicForGood;
        m.fault_at = m.ops;
        CHECK(speaking(m, path, 200) == 0u);
    }
    { /* the amplifiers do not go off when they should */
        Model m;
        Player path(m);
        CHECK(path.open() && path.start(kRing, kRingBytes) && speaking(m, path, 10) == 10u);
        m.fault = Fault::BusForGood;
        m.fault_at = m.ops;
        m.jack.plug(true);
        CHECK(!path.tick() && path.failed() && (m.codec[kCodecCore] & 0x0F00u) == 0u);
        silent(m);
    }
    { /* or do not go on again */
        Model m;
        m.jack = SimChip(true);
        Player path(m);
        CHECK(path.open() && path.start(kRing, kRingBytes));
        m.fault = Fault::Forbidden;
        m.fault_at = m.ops;
        m.jack.plug(false);
        uint32_t ticks = 0;
        for (; path.tick(); ++ticks)
            m.wait_us(10000u);
        CHECK(ticks < 100u && path.failed() && m.ons == 0u);
        asleep(m);
    }
    { /* the boot argument that ignores the jack */
        Model m;
        m.jack = SimChip(true);
        m.mode = jack::Mode::Ignore;
        Player path(m);
        CHECK(path.open() && path.start(kRing, kRingBytes) && speaking(m, path, 100) == 100u);
    }
}

/* macOS with speakers and headphones: each has its own level, and nothing is heard while the ring may hold the other one's sound. */
static void both_outputs() {
    for (const bool louder : {false, true}) {
        Model m;
        m.at_desk = true;
        m.louder = louder;
        Player path(m);
        const uint32_t plug_top = louder ? kGainFieldLoud : kGainFieldMax, plug_step = louder ? 9u : 18u;
        CHECK(path.open());
        for (int round = 0; round < 3; ++round) {
            CHECK(path.start(kRing, kRingBytes) && path.speaking());
            CHECK(speaking(m, path, 20) == 20u && path.level() == kGainFieldSpeakers);
            CHECK(m.codec[kCodecGain] == both(kGainSpeakers) && !m.held);
            for (int plugs = 0; plugs < 3; ++plugs) {
                m.jack.plug(true);
                CHECK(speaking(m, path, 1) == 0u && path.level() == 0u);
                for (uint32_t i = 0; i < 30u; ++i) /* longer than the ring */
                    CHECK(speaking(m, path, 1) == 0u && path.level() == 0u);
                CHECK(speaking(m, path, 40) == 0u && path.level() == plug_top);
                CHECK(m.codec[kCodecGain] == both(plug_step) && m.held == louder);
                m.jack.plug(false);
                uint32_t ticks = 0;
                while (speaking(m, path, 1) == 0u)
                    CHECK(++ticks < 200u);
                CHECK(path.level() == 0u && m.codec[kCodecGain] == both(kGainSpeakers) && !m.held);
                for (uint32_t i = 0; i < 30u; ++i)
                    CHECK(speaking(m, path, 1) == 1u && path.level() == 0u);
                CHECK(speaking(m, path, 40) == 40u && path.level() == kGainFieldSpeakers);
            }
            /* It ends with headphones, and they are out at the next start; or the codec has been off in between. */
            m.jack.plug(true);
            CHECK(speaking(m, path, 100) == 0u && path.level() == plug_top);
            path.stop();
            if (round == 1) path.rest();
            if (round == 1) CHECK(!m.held);
            if (round == 2) {
                CHECK(path.start(kRing, kRingBytes) && !path.speaking() &&
                      m.codec[kCodecGain] == both(plug_step));
                CHECK(speaking(m, path, 20) == 0u && path.level() == plug_top);
                path.stop();
            }
            m.jack.plug(false);
            m.wait_us(500000u);
        }
        path.rest();
        CHECK(!path.failed() && !m.held);
        codec_off(m);
    }
    /* Any operation fails, once or for good, on the way to the headphones and back: watch() has the rules, and the next start works. */
    for (const Fault fault : {Fault::Pmic, Fault::PmicForGood, Fault::Bus, Fault::BusForGood}) {
        uint32_t failed = 0;
        for (uint32_t at = 1;; ++at) {
            Model m;
            m.at_desk = m.louder = true;
            Player path(m);
            CHECK(path.open() && path.start(kRing, kRingBytes));
            m.fault = fault;
            m.fault_at = m.ops + at;
            bool good = true;
            for (int i = 0; i < 260 && good; ++i) {
                if (i == 5) m.jack.plug(true);
                if (i == 100) m.jack.plug(false);
                m.wait_us(10000u);
                good = path.tick();
            }
            const bool struck = m.ops >= m.fault_at;
            failed += !good;
            if (!good) CHECK(!path.speaking() && path.level() == 0u);
            if (path.running()) path.stop();
            path.rest();
            m.fault = Fault::None;
            m.jack.plug(false);
            m.wait_us(500000u);
            CHECK(path.start(kRing, kRingBytes));
            CHECK(speaking(m, path, 150) > 50u && path.level() == kGainFieldSpeakers && !m.held);
            if (!struck) break;
            if (at > 300u) at += 12u;
        }
        CHECK(failed > 3u);
    }
}

static void plug_detection() {
    constexpr uint16_t kPlugged = 0x2001u, kEmpty = 0x20FFu;
    /* A start looks five times: one other answer among them, and the speakers wait. */
    for (uint32_t at = 0; at < 6; ++at)
        for (const uint16_t other : {kPlugged, uint16_t{0x0040}, uint16_t{0xFFFF}}) {
            Model m;
            Player path(m);
            CHECK(path.open());
            m.jack_answers.assign(at, kEmpty);
            m.jack_answers.push_back(other);
            CHECK(path.start(kRing, kRingBytes) && path.speaking() == (at == 5u));
            CHECK(m.logged("headphones: the speakers stay off") == (at < 5u && other == kPlugged));
            CHECK(m.logged("the jack is not clear: the speakers stay off") == (at < 5u && other != kPlugged));
        }
    /* A write of the set-up is lost, and nobody says so. The speakers go on only if everything reads right, and in the end they do. */
    uint32_t first = 0, second = 0;
    {
        Model m;
        Player path(m);
        CHECK(path.open());
        first = m.jack_writes;
        CHECK(path.start(kRing, kRingBytes) && path.speaking());
        second = m.jack_writes - first;
        CHECK(first > 20u && second > 20u);
    }
    const auto detecting = [](Model &m) {
        for (const Expected &w : kDetecting)
            if ((m.codec[w.reg] & w.mask) != w.value) return false;
        return true;
    };
    for (uint32_t lost = 0; lost < second; ++lost) {
        Model m;
        std::vector<std::pair<uint16_t, uint16_t>> fresh;
        for (const Expected &w : kDetecting)
            fresh.emplace_back(w.reg, m.codec[w.reg]);
        m.jack_lost = first + lost;
        Player path(m);
        CHECK(path.open() && m.jack_writes == first);
        for (const auto &[reg, value] : fresh) /* as before the first one */
            m.codec[reg] = value;
        CHECK(path.start(kRing, kRingBytes) && (!path.speaking() || detecting(m)));
        for (int i = 0; i < 100; ++i)
            CHECK(speaking(m, path, 1) == 0u || detecting(m));
        CHECK(speaking(m, path, 100) == 100u && detecting(m) && path.level() == kGainFieldMax);
    }
    { /* what is lost later is set right by the next start, before the speakers go on */
        Model m;
        Player path(m);
        CHECK(path.open() && path.start(kRing, kRingBytes) && path.speaking());
        path.stop();
        m.codec[0x268C] = 0u;
        CHECK(path.start(kRing, kRingBytes) && path.speaking() && m.codec[0x268C] == 0x0067u);
    }
    { /* a test of the detection: every change is logged once, and the speakers never go on */
        Model m;
        m.mode = jack::Mode::Test;
        Player path(m);
        CHECK(path.open());
        for (int round = 0; round < 2; ++round) {
            CHECK(path.start(kRing, kRingBytes) && speaking(m, path, 200) == 0u);
            m.jack.plug(round == 0);
            CHECK(speaking(m, path, 200) == 0u && path.level() == kGainFieldMax);
            path.stop();
        }
        uint32_t lines = 0;
        for (size_t at = 0; (at = m.log.find("the jack: 0x26bc", at)) != std::string::npos; ++at)
            ++lines;
        CHECK(lines == 4u && m.ons == 0u); /* ff, 2001, 2003, and ff after the repair */
    }
    for (
        const bool louder :
        {false,
         true}) { /* headphones only: no settings, no speakers, and sound only while something is plugged in */
        const uint32_t top = louder ? 63310u : kGainFieldMax, step = louder ? 9u : 18u;
        Model m;
        m.mode = jack::Mode::Headphones;
        m.louder = louder;
        m.tuned = false;
        Player path(m);
        CHECK(path.open());
        for (int round = 0; round < 3; ++round) {
            CHECK(path.start(kRing, kRingBytes));
            CHECK(speaking(m, path, 200) == 0u && path.level() == 0u && path.plug() == jack::State::Empty);
            m.jack.plug(true);
            CHECK(speaking(m, path, 100) == 0u && path.level() >= top);
            CHECK(m.codec[kCodecGain] == both(step) && path.level() <= kGainFieldLoud);
            m.jack.plug(false);
            m.wait_us(200000u); /* the chip's own debounce */
            CHECK(path.tick() && path.level() == 0u && (m.r(Block::Afe, kGain) >> 16) == 0u);
            CHECK(speaking(m, path, 200) == 0u && path.level() == 0u);
            path.stop();
            m.jack.plug(true); /* and out, while nothing plays: seen by the next start */
            m.wait_us(500000u);
            if (round == 0) m.jack.plug(false);
            m.wait_us(500000u);
            CHECK(path.start(kRing, kRingBytes));
            CHECK(speaking(m, path, 100) == 0u && path.level() == (round == 0 ? 0u
                                                                   : louder   ? kGainFieldLoud
                                                                              : top));
            path.stop();
            m.jack.plug(false);
            m.wait_us(500000u);
        }
        path.rest(); /* down from there, quietly */
        CHECK(m.ons == 0u && !path.failed());
        codec_off(m);
    }
    for (const jack::Mode mode :
         {jack::Mode::Follow, jack::Mode::Ignore, jack::Mode::Test}) { /* and never in a mode with speakers */
        Model m;
        m.mode = mode;
        m.louder = true;
        Player path(m);
        CHECK(path.open() && path.start(kRing, kRingBytes));
        (void)speaking(m, path, 200);
        CHECK(path.level() <= kGainFieldMax && m.codec[kCodecGain] == both(kGainInUse));
    }
    { /* a bit that never rests does not fill the log, and the real changes are still in it */
        Model m;
        m.mode = jack::Mode::Test;
        Player path(m);
        CHECK(path.open());
        for (int round = 0; round < 2; ++round) {
            m.log.clear();
            CHECK(path.start(kRing, kRingBytes));
            for (int i = 0; i < 1000; ++i) {
                m.jack_reads = (i < 500 ? 0xFF : 1) | (i % 2) << 9;
                CHECK(speaking(m, path, 1) == 0u);
            }
            const auto lines = std::count(m.log.begin(), m.log.end(), '\n');
            CHECK(lines > 100 && lines < 106 && m.logged("only changes of the answer"));
            CHECK(m.log.rfind("the jack: 0x26bc") > m.log.find("only changes of the answer"));
            path.stop();
        }
    }
    { /* a supply that Linux has left on is told, not changed */
        Model m;
        m.codec[0x2528] = 0x0071;
        Player path(m);
        CHECK(path.open() && m.logged("supply on: 0x2528 0x3005") && m.codec[0x2528] == 0x3005u);
    }
    { /* a bad contact: a few changes, then the speakers stay off until the next start */
        Model m;
        Player path(m);
        CHECK(path.open() && path.start(kRing, kRingBytes) && m.ons == 2u);
        for (int i = 0; i < 40; ++i) {
            m.jack.plug(true);
            speaking(m, path, 1);
            m.jack.plug(false);
            speaking(m, path, kEmptyTicks + 80u);
        }
        CHECK(m.ons == 14u && !path.speaking() && m.logged("comes and goes"));
        CHECK(speaking(m, path, 10000) == 0u && path.level() == kGainFieldMax);
        path.stop();
        CHECK(path.start(kRing, kRingBytes) && path.speaking());
        /* Somebody who plugs and unplugs now and then never gets there. */
        for (int i = 0; i < 40; ++i) {
            m.jack.plug(true);
            CHECK(speaking(m, path, 700) == 0u);
            m.jack.plug(false);
            CHECK(speaking(m, path, 700) > 600u);
        }
    }
}

/* The detection keeps its first answer, as on the device, until it is acknowledged or set up again. */
static void old_answers() {
    for (const auto kind : {SimChip::Kind::AcknowledgeIsEnough, SimChip::Kind::NeedsSetUp,
                            SimChip::Kind::Stuck, SimChip::Kind::AsSeen, SimChip::Kind::Blind}) {
        /* NeedsSetUp, a chip that nobody has seen, takes the acknowledgement only when the detection goes on again. mt6359_plug.hpp wants
         * the change gone before that, so it never does: safe, and as good as stuck. */
        const bool stuck =
            kind == SimChip::Kind::Stuck || kind == SimChip::Kind::Blind || kind == SimChip::Kind::NeedsSetUp;
        Model m;
        m.jack = SimChip(false, kind);
        Player path(m);
        CHECK(path.open() && path.start(kRing, kRingBytes) && speaking(m, path, 10) == 10u);
        for (int round = 0; round < 5; ++round) {
            m.jack.plug(true);
            CHECK(speaking(m, path, 300) == 0u && path.level() == kGainFieldMax);
            m.jack.plug(false);
            const uint32_t on = speaking(m, path, 1000);
            CHECK(stuck ? on == 0u : on > 850u);
            CHECK(path.level() == kGainFieldMax); /* the stream goes on */
        }
        CHECK(m.logged("is stuck") == stuck && m.logged("set up again"));
        const uint32_t writes = m.jack_writes;
        CHECK((speaking(m, path, 3000) == 0u) == stuck &&
              m.jack_writes == writes); /* it leaves the chip alone */
        path.stop();
        path.rest();
        codec_off(m);
    }
    { /* As seen on the device: the first plug is acknowledged while the detection runs, and the second is not seen. The
       * waiting change tells it while something plays, and the next start sees the plug. */
        Model m;
        Player path(m);
        const auto acknowledge = [&] {
            m.jack.plug(true);
            m.jack.plug(false);
            m.jack.written(0x26AC, 0x1500u);
            m.jack.written(0x26AC, 0x1000u);
            m.jack.plug(true);
            CHECK(m.jack.read(0x26BC, 0) == 0x20FFu && m.jack.read(0x26AC, 0x1000) == 0x1004u);
        };
        CHECK(path.open() && path.start(kRing, kRingBytes) && path.speaking());
        acknowledge();
        CHECK(path.tick() && !m.amplifier_on() && speaking(m, path, 1000) == 0u);
        CHECK(path.plug() == jack::State::Plugged);
        path.stop();
        m.jack = SimChip();
        acknowledge();
        const uint32_t ons = m.ons;
        CHECK(path.start(kRing, kRingBytes) && m.logged("headphones: the speakers stay off"));
        CHECK(speaking(m, path, 1000) == 0u && m.ons == ons);
    }
    { /* pulled out while nothing plays: the next start does not keep the old answer */
        Model m;
        Player path(m);
        CHECK(path.open());
        m.jack.plug(true);
        m.jack.plug(false);
        CHECK(path.start(kRing, kRingBytes) && path.speaking() && speaking(m, path, 200) == 200u);
    }
    /* The machine stops before or in the middle of a repair, which ends at its next look: nothing half acknowledged. */
    uint32_t cut_short = 0u;
    for (uint32_t after = 0u; after < 60u; ++after) {
        Model m;
        m.jack = SimChip(false, SimChip::Kind::Stuck);
        Player path(m);
        CHECK(path.open() && path.start(kRing, kRingBytes) && speaking(m, path, 100) > 50u);
        m.jack.plug(true);
        m.jack.plug(false);
        uint32_t asked = 0u, writes = 0u;
        m.ends = [&] {
            if (asked++ == after) writes = m.jack_writes;
            return asked > after;
        };
        CHECK(speaking(m, path, 300) == 0u);
        if (asked <= after) continue;
        cut_short += writes != 0u;
        CHECK(m.jack_writes == writes && (m.codec[0x26AC] & 0x0500u) == 0u);
    }
    CHECK(cut_short > 10u);
    /* The power chip fails at any point of a repair: the speakers stay off or come later, and the headphones play. */
    for (uint32_t at = 0; at < 200; ++at) {
        Model m;
        m.jack = SimChip(true);
        Player path(m);
        CHECK(path.open() && path.start(kRing, kRingBytes));
        speaking(m, path, 10);
        m.jack.plug(false);
        m.fault = at % 2 ? Fault::PmicForGood : Fault::Pmic;
        m.fault_at = m.ops + at / 2;
        for (uint32_t i = 0; i < 300 && path.tick(); ++i) {
            m.wait_us(10000u);
            CHECK(path.speaking() == m.amplifier_on());
        }
        CHECK(!m.amplifier_on() || m.fault == Fault::Pmic || m.ops < m.fault_at);
    }
    /* A register has changed by itself, and any one write of the repair is lost, or refused once: no speakers until all is
     * as it should be. */
    const auto as_set_up = [](Model &m) {
        for (const Expected &w : kDetecting)
            if ((m.codec[w.reg] & w.mask) != w.value) return false;
        return true;
    };
    for (const uint16_t changed : {0x268C, 0x2528, 0x2532, 0x252C})
        for (uint32_t which = 0; which < 45u; ++which)
            for (const bool refused : {false, true}) {
                Model m;
                Player path(m);
                CHECK(path.open() && path.start(kRing, kRingBytes));
                m.jack.plug(true);
                speaking(m, path, 10);
                m.codec[changed] = 0x1800u;
                m.jack.plug(false);
                if (refused)
                    m.fault = Fault::Pmic, m.fault_at = m.ops + 8u * which;
                else
                    m.jack_lost = m.jack_writes + which;
                for (uint32_t i = 0; i < 600 && path.tick(); ++i) {
                    CHECK(!m.amplifier_on() || as_set_up(m));
                    m.wait_us(10000u);
                }
                /* A refused access may also hit the look at the codec before the amplifiers go on. */
                CHECK(m.amplifier_on() != path.failed() && (refused || !path.failed()));
                CHECK((m.codec[0x26AC] & 0x0500u) == 0u);
            }
    { /* the chip's own bits in that register change between reading and writing: once is no matter */
        Model m;
        m.jack = SimChip(false, SimChip::Kind::AcknowledgeIsEnough);
        Player path(m);
        CHECK(path.open() && path.start(kRing, kRingBytes));
        m.jack.plug(true);
        speaking(m, path, 10);
        m.jack.plug(false);
        m.seen_refused = 1u;
        speaking(m, path, 10);
        CHECK(m.logged("set up again") && !m.logged("does not answer"));
        /* An acknowledgement is ended even if its beginning was not confirmed. */
        m.jack.plug(true);
        speaking(m, path, 200);
        m.jack.plug(false);
        m.seen_unsure = 2u;
        speaking(m, path, 10);
        CHECK(m.seen_unsure == 0u && (m.codec[0x26AC] & 0x0500u) == 0u);
        CHECK(speaking(m, path, 300) > 100u); /* what counts is what it reads, and that is right */
    }
    /* Any plugging and unplugging, also in the middle of a repair: never the speakers with a plug in. */
    uint32_t random = 1u, spoke = 0u;
    const auto next = [&](uint32_t below) {
        return (random = random * 1664525u + 1013904223u) / 65536u % below;
    };
    for (int run = 0; run < 60; ++run) {
        Model m;
        m.jack = SimChip(false, static_cast<SimChip::Kind>(run % SimChip::kKinds));
        Player path(m);
        CHECK(path.open() && path.start(kRing, kRingBytes));
        for (int i = 0; i < 40; ++i) {
            m.jack.plug(!m.jack.plugged());
            for (uint32_t ticks = next(next(3u) ? 12u : 400u); ticks-- > 0u;) {
                CHECK(path.tick());
                CHECK(!m.amplifier_on() || !m.jack.plugged());
                spoke += m.amplifier_on();
                m.wait_us(10000u);
            }
        }
    }
    CHECK(spoke > 1000u);
}

static void microphone_off(Model &m) {
    CHECK((m.codec[0x2508] & 0x1007u) == 0u && m.codec[0x2526] == 0u && (m.codec[0x238E] & 1u) == 0u);
    CHECK((m.r(Block::Afe, kAfeStreams) & kVul12On) == 0u && (m.r(Block::Gpio, 0x4B0) & 0xFF00u) == 0u);
    CHECK((m.r(Block::Afe, kAfeGates) & kGateUplink) != 0u);
}

static void records() {
    Model m;
    Player path(m);
    Recording<Model> mic(m, path.front());
    CHECK(!mic.start(kRing, kRingBytes) && path.open() && mic.open());
    CHECK(mic.link().used.measured && mic.link().used.phase0 == 0u && mic.link().used.phase1 == 0u);
    CHECK(mic.link().plain.lane0.number[1] == 3u && mic.link().plain.lane0.number[2] == 4u &&
          mic.link().plain.lane1.number[1] == 4u && mic.link().plain.lane1.number[42] == 4u);
    asleep(m);
    codec_off(m);
    microphone_off(m);
    for (int round = 0; round < 3; ++round) {
        const uint64_t before = m.now;
        CHECK(mic.start(kRing, kRingBytes) && !mic.start(kRing, kRingBytes) && m.now - before < 10000u);
        CHECK(m.codec[0x23E4] == 0u && (m.r(Block::Afe, kLink) & kLinkCalibrated) != 0u);
        m.recording = true;
        uint32_t at = 0, last = 0;
        for (int i = 0; i < 100; ++i) {
            m.wait_us(10000u);
            CHECK(mic.tick() && mic.position(at) && at != last && at < kRingBytes);
            last = at;
        }
        m.recording = false;
        mic.stop();
        mic.stop();
        asleep(m);
        codec_off(m);
        microphone_off(m);
        CHECK(!mic.position(at));
    }
    CHECK(!mic.failed() && m.log.empty() && m.ons == 0u);
}

/* The link's phases: 0 and 0 with the inverted clock, unless the choice is asked for and the meter sees that clock. Whatever the pictures
 * say, recording goes on. */
static void link() {
    for (const bool choice : {false, true})
        for (const uint32_t shift :
             {0u, 5u, 20u}) /* how far the inverted clock moves the edges. 0: the meter does not see it */
            for (uint32_t a = 1; a < 46u; ++a)
                for (uint32_t b : {1u, 2u, 20u, 42u, 43u})
                    for (uint32_t ahead = 0; ahead < 2; ++ahead) {
                        Model m;
                        m.edge[0] = a;
                        m.edge[1] = b;
                        m.shift = shift;
                        m.cycles[1] += ahead;
                        Player path(m);
                        Recording<Model> mic(m, path.front());
                        mic.phases_by_choice(choice);
                        CHECK(path.open() && mic.open());
                        const auto &l = mic.link();
                        CHECK(l.plain.lane0.number[0] == 3u && l.plain.lane1.number[0] == 3u + ahead);
                        CHECK(l.differ == (shift != 0u && (a < 43u || b < 43u)));
                        const bool chosen = choice && l.differ;
                        if (chosen)
                            CHECK(l.used.measured == l.choice.measured && l.used.phase0 == l.choice.phase0 &&
                                  l.used.phase1 == l.choice.phase1);
                        else
                            CHECK(l.used.measured == (ahead == 0u) && l.used.phase0 == 0u &&
                                  l.used.phase1 == 0u);
                        if (l.choice.measured &&
                            l.differ) { /* far from the edge that the second picture shows */
                            const auto far = [&](uint32_t phase, uint32_t edge) {
                                return phase + 2u <= edge + shift || phase >= edge + shift + 1u;
                            };
                            CHECK(l.choice.room >= 2u && far(l.choice.phase0, a) && far(l.choice.phase1, b));
                        }
                        CHECK(mic.start(kRing, kRingBytes));
                        CHECK(m.codec[0x23E4] == (l.used.phase1 << 8 | l.used.phase0));
                        CHECK(((m.r(Block::Afe, kLink) & kLinkCalibrated) != 0u) == l.used.measured);
                        CHECK((m.r(Block::Afe, kLinkDelay) & kLinkDelayMask) ==
                              (l.used.measured ? l.used.alignment : 0u));
                        mic.stop();
                        microphone_off(m);
                    }
    Model m;
    m.silent_lanes = 2u;
    Player path(m);
    Recording<Model> mic(m, path.front());
    CHECK(path.open() && mic.open() && !mic.link().used.measured &&
          m.logged("not measured, going on with 0"));
    CHECK(mic.start(kRing, kRingBytes) && (m.r(Block::Afe, kLink) & kLinkCalibrated) == 0u);
    mic.stop();
    asleep(m);
}

/* Both directions at once, starting and stopping in every order. The model watches that neither disturbs the other. */
static void together() {
    for (uint32_t order = 0; order < 256; ++order) {
        Model m;
        Player path(m);
        Recording<Model> mic(m, path.front());
        CHECK(path.open() && mic.open());
        for (uint32_t step = 0; step < 8; ++step) {
            if (order >> step & 1u) {
                if (mic.running()) {
                    m.recording = false;
                    mic.stop();
                    microphone_off(m);
                } else {
                    CHECK(mic.start(kRing + 0x100000u, kRingBytes));
                    m.recording = true;
                }
            } else if (path.running()) {
                path.stop();
            } else if (step % 3u == 2u && path.codec_on()) {
                path.rest();
            } else {
                CHECK(path.start(kRing, kRingBytes));
            }
            for (int i = 0; i < 8; ++i) {
                m.wait_us(10000u);
                CHECK((!path.running() || path.tick()) && (!mic.running() || mic.tick()));
            }
        }
        m.recording = false;
        if (order % 2u) mic.stop();
        path.stop();
        path.rest();
        mic.stop();
        asleep(m);
        codec_off(m);
        microphone_off(m);
        CHECK(m.log.empty());
    }
}

/* The microphone fails at every place, alone and while the speakers play, and they go on. */
static void microphone_faults() {
    for (const bool playing : {false, true}) {
        uint32_t stopped = 0;
        for (uint32_t at = 1;; ++at) {
            Model m;
            Player path(m);
            Recording<Model> mic(m, path.front());
            CHECK(path.open());
            if (!playing) { /* also while it is measured */
                m.fault = Fault::Pmic;
                m.fault_at = m.ops + at;
            }
            if (!mic.open()) {
                asleep(m);
                CHECK(!mic.start(kRing, kRingBytes));
                continue;
            }
            const uint32_t opened = m.ops;
            if (playing) {
                CHECK(path.start(kRing, kRingBytes));
                m.fault = Fault::Pmic;
                m.fault_at = m.ops + at;
            }
            const bool started = mic.start(kRing + 0x100000u, kRingBytes);
            if (!started) {
                ++stopped;
                CHECK(mic.failed() && !mic.running());
            }
            mic.stop();
            const bool struck = m.ops >= m.fault_at;
            m.fault = Fault::None;
            if (playing) CHECK(speaking(m, path, 80) >= 20u);
            CHECK(mic.start(kRing + 0x100000u, kRingBytes)); /* it was one hiccup */
            mic.stop();
            microphone_off(m);
            path.stop();
            path.rest();
            asleep(m);
            if (!struck) break;
            if (!playing && at > 100u && m.fault_at + 100u < opened)
                at += 6u; /* the measurement is long, and each step of it alike */
        }
        CHECK(stopped > 40u);
    }
    for (const uint32_t after : {0u, 3000u, 50000u}) {
        Model m;
        Player path(m);
        Recording<Model> mic(m, path.front());
        CHECK(path.open() && mic.open() && mic.start(kRing, kRingBytes));
        m.fault = Fault::Standstill;
        m.fault_at = static_cast<uint32_t>(m.now) + after;
        int ticks = 0;
        for (; mic.tick(); ++ticks)
            m.wait_us(10000u);
        CHECK(ticks < 12 && mic.failed());
        asleep(m);
        microphone_off(m);
    }
    Model m; /* a halt */
    Player path(m);
    Recording<Model> mic(m, path.front());
    CHECK(path.open() && mic.open() && mic.start(kRing, kRingBytes));
    mic.quick_stop();
    CHECK(!mic.running() && (m.r(Block::Afe, kAfeStreams) & kVul12On) == 0u);
}

int main() {
    limits();
    lists();
    plays();
    refuses();
    faults();
    while_playing();
    joints();
    headphones();
    both_outputs();
    plug_detection();
    old_answers();
    records();
    link();
    together();
    microphone_faults();
    std::puts("mt6893 audio path: ok");
}
