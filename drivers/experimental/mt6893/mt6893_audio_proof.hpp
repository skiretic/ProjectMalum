// SPDX-License-Identifier: MIT
#pragma once
/* Does a tone really go through the chip? The front end and the codec show the samples that pass them. This looks at them while
 * a tone plays, and compares the loudest with what it should be. In Linux, with a tone that was heard, both
 * agreed to a thousandth. It ends at the codec's input: that the headphone buffer is on is only read back, and what comes out
 * of the jack, only an ear knows. */

#include <stdint.h>

namespace malum::mt6893_audio {

inline constexpr uint32_t kMonitorLeft = 0xBC8u, kMonitorRight = 0xBC4u; /* AFE: before the gain, 32 bits */
inline constexpr uint32_t kMonitorOut =
    0xC64u; /* the left side after the gain: 28 bits with sign, 1 << 23 is full scale */
inline constexpr uint16_t kCodecData = 0x23C6u; /* the top of what has arrived: left 7:0, right 15:8 */
inline constexpr uint16_t kCodecFifo = 0x23BCu; /* bits 1:0: overrun, empty */
inline constexpr uint16_t kCodecLink = 0x23C0u;

struct Reading {
    uint32_t left, right, out, gain;
    uint16_t data, fifo, link;
    bool codec; /* kCodecRunning is as written */
};

/* Before anybody listens to it: is what the front end has louder than `level` of 65536 allows? `r` needs only the monitors and
 * the gain. Silence may be this far from 0: */
inline constexpr uint32_t kSilence = 32u;
/* How much more than the samples' limit is let through, in percent of it. Before the gain the monitors show the samples themselves, and
 * after it a low tone is as large as they are: 5 % is for rounding. */
inline constexpr uint32_t kRoomSamples = 105u;
/* Any other sound is larger after the gain: the chip's filter draws the curve through the samples, and between two of them that goes
 * higher than both. Music that is limited sample by sample does it by 2 dB. The monitor shows a sample about 33 samples late, so the filter
 * reaches no further than that to either side, and the most that 66 samples at the limit can add up to in one is 3.44 times the limit
 * (sin(x) / x, cut off there; with softer ends less). 10.9 dB. */
inline constexpr uint32_t kRoomFilter = 350u;
inline constexpr bool louder_than(const Reading &r, uint32_t level,
                                  uint32_t room_after = kRoomSamples) noexcept {
    const auto size = [](int32_t v) { return v < 0 ? -int64_t{v} : int64_t{v}; };
    const int64_t most = level < kSilence ? kSilence : level;
    const int64_t before = (most << 15) * kRoomSamples / 100,
                  after = most * int64_t{r.gain} / 512 * room_after / 100 + 2;
    return size(static_cast<int32_t>(r.left)) > before || size(static_cast<int32_t>(r.right)) > before ||
           size(static_cast<int32_t>(r.out << 4) >> 4) > after;
}

/* An amplifier's registers 0 to A, 59 to 60 and up to 7A. Their values are the vendor's: only the log of a test shows them. */
inline constexpr uint32_t kAmplifierRegisters = 39u;
inline constexpr uint8_t amplifier_register(uint32_t k) noexcept {
    return static_cast<uint8_t>(k < 11u ? k : k == 11u ? 0x59u : 0x60u + k - 12u);
}
struct AmplifierState {
    uint8_t value[2][kAmplifierRegisters];
    template <class Out> void tell(Out &out, uint32_t step) const noexcept {
        for (uint32_t chip = 0u; chip < 2u; ++chip)
            for (uint32_t k = 0u; k < kAmplifierRegisters; k += 13u) {
                const uint8_t *v = value[chip] + k;
                out.say("AUDIO TEST AMPLIFIER %u, step %u, from %x: %x %x %x %x %x %x %x %x %x %x %x %x %x\n",
                        chip, step, uint32_t{amplifier_register(k)}, v[0], v[1], v[2], v[3], v[4], v[5], v[6],
                        v[7], v[8], v[9], v[10], v[11], v[12]);
            }
    }
};

/* How strong the test's tone is at the microphone, whatever else there is to hear: 480 Hz only, in blocks of 100 ms. Keeps no sound. */
class Ear {
  public:
    void forget() noexcept { *this = {}; }
    void add(int32_t sample, int32_t sine, int32_t cosine) noexcept { /* 24 bits; the others 32 */
        block_[0] += int64_t{sample} * (sine >> 12);
        block_[1] += int64_t{sample} * (cosine >> 12);
        if (++count_ < kBlock) return;
        sum_[0] += block_[0], sum_[1] += block_[1];
        block_[0] = block_[1] = 0;
        count_ = 0u;
        ++blocks_;
    }
    uint32_t blocks() const noexcept { return blocks_; }
    /* Tenths of a dB below full scale. `sine`: the peak of the one given. */
    template <class Below> uint32_t tenths(int32_t sine, Below below) const noexcept {
        if (blocks_ == 0u) return 999u;
        const auto part = [&](int64_t sum) {
            const int64_t v = sum / static_cast<int64_t>(blocks_ * kBlock) * 2 * 16 / (sine >> 12);
            return static_cast<uint64_t>(v * v);
        };
        const uint64_t square = part(sum_[0]) + part(sum_[1]);
        uint64_t root = 0u;
        for (uint64_t bit = uint64_t{1} << 31; bit != 0u; bit >>= 1)
            if ((root | bit) * (root | bit) <= square) root |= bit;
        return below(root, uint64_t{1} << 27); /* 16 for the fraction */
    }

  private:
    static constexpr uint32_t kBlock = 4800u;
    int64_t block_[2] = {}, sum_[2] = {};
    uint32_t count_ = 0u, blocks_ = 0u;
};

class Proof {
  public:
    static constexpr uint32_t kEnough = 5u, kReadings = 20u;
    static constexpr uint32_t kLeast = 700u, kMost = 1050u; /* thousandths of what the peak should be */

    /* `level`, of 65536: the tone's */
    void add(const Reading &r, uint32_t level) noexcept {
        if (count_ != 0u) {
            data_left_ += (r.data & 0xFFu) != (last_.data & 0xFFu);
            data_right_ += (r.data >> 8) != (last_.data >> 8);
        }
        ++count_;
        const uint64_t before = uint64_t{level} << 15, after = uint64_t{level} * r.gain >> 9;
        most(left_, size(static_cast<int32_t>(r.left)), before);
        most(right_, size(static_cast<int32_t>(r.right)), before);
        most(out_, size(static_cast<int32_t>(r.out << 4) >> 4), after);
        fifo_ += (r.fifo & 3u) != 0u;
        codec_ = codec_ && r.codec;
        if (r.gain < gain_) gain_ = r.gain;
        last_ = r;
    }
    /* `left`, `right`: which side plays. Null: nothing. */
    const char *missing(bool left, bool right, uint32_t gain) const noexcept {
        if (count_ < kReadings) return "too few readings";
        if (!codec_) return "the codec is not as written";
        if (gain_ != gain) return "the gain field is too low";
        if (!fits(left_, left) || !fits(right_, right)) return "the front end reads something else";
        if (!fits(out_, left)) return "something else leaves the front end";
        if ((left && data_left_ < kEnough) || (right && data_right_ < kEnough))
            return "nothing arrives in the codec";
        return fifo_ != 0u ? "the codec loses samples" : nullptr;
    }
    template <class Out> void tell(Out &out) const noexcept {
        out.say("AUDIO TEST PROOF: %u readings; peak in thousandths of the tone: left %u, right %u, left "
                "after the gain %u\n",
                count_, left_, right_, out_);
        out.say("AUDIO TEST PROOF: the codec's input changed %u times left, %u right; lost %u, gain %u, "
                "codec %s\n",
                data_left_, data_right_, fifo_, gain_, codec_ ? "as written" : "NOT AS WRITTEN");
        out.say("AUDIO TEST PROOF: last bc8=%x bc4=%x c64=%x 23c6=%x 23bc=%x 23c0=%x\n", last_.left,
                last_.right, last_.out, last_.data, last_.fifo, last_.link);
    }

    /* All that counts, in one line: the middle of a long log is lost on the device, its end is not. */
    template <class Out>
    void sum_up(Out &out, uint32_t step, uint32_t level, const char *missing) const noexcept {
        out.say("AUDIO TEST PROOF: step %u at %u: peak %u, %u, after the gain %u; codec %u, %u; %s\n", step,
                level, left_, right_, out_, data_left_, data_right_, missing == nullptr ? "ok" : missing);
    }

  private:
    static uint32_t size(int32_t v) noexcept {
        return v < 0 ? 0u - static_cast<uint32_t>(v) : static_cast<uint32_t>(v);
    }
    static void most(uint32_t &peak, uint32_t now, uint64_t full) noexcept {
        const uint64_t part = full == 0u ? 0u : uint64_t{now} * 1000u / full;
        const uint32_t p = part > 999999u ? 999999u : static_cast<uint32_t>(part);
        if (p > peak) peak = p;
    }
    static bool fits(uint32_t peak, bool plays) noexcept {
        return plays ? peak >= kLeast && peak <= kMost : peak == 0u;
    }

    Reading last_ = {};
    uint32_t count_ = 0u, left_ = 0u, right_ = 0u, out_ = 0u, data_left_ = 0u, data_right_ = 0u, fifo_ = 0u,
             gain_ = ~0u;
    bool codec_ = true;
};

/* Every register of this path as Linux has it on the device while its stream runs and is heard. */
struct Known {
    uint32_t reg, linux;
};
inline constexpr Known kLinuxCodec[] = {
    {0x00D8u, 0x0249u}, {0x00DEu, 0x0049u}, {0x07A8u, 0xA100u}, {0x1C9Au, 0x0001u}, {0x1C9Eu, 0x0003u},
    {0x230Cu, 0x0000u}, {0x2388u, 0x0001u}, {0x238Au, 0x0001u}, {0x2394u, 0x0000u}, {0x2396u, 0x003Au},
    {0x239Au, 0xCBA1u}, {0x239Eu, 0x000Bu}, {0x23CAu, 0x0210u}, {0x23E8u, 0x3000u}, {0x24DEu, 0xC801u},
    {0x2536u, 0x0001u}, {0x2588u, 0x3AFFu}, {0x258Au, 0x7703u}, {0x258Cu, 0x8133u}, {0x2590u, 0x0000u},
    {0x259Au, 0xF200u}, {0x259Cu, 0x0087u}, {0x259Eu, 0x4880u}, {0x25A0u, 0x0014u}, {0x25A2u, 0x0001u},
    {0x25A4u, 0x0015u}, {0x2608u, 0x0000u}, {0x260Cu, 0x0912u}};
inline constexpr Known kLinuxFront[] = {
    {0x0u, 0xB0FD4038u},   {0x10u, 0x00000011u},  {0x2Cu, 0x00000020u},  {0x30u, 0x00000040u},
    {0x48u, 0xFFFFFFFFu},  {0x4Cu, 0x0A313022u},  {0x108u, 0x83001803u}, {0x10Cu, 0x1F400000u},
    {0x124u, 0x60006001u}, {0x260u, 0x00000000u}, {0x264u, 0x00000000u}, {0x8CCu, 0x00000001u},
    {0x90Cu, 0x00000000u}, {0x910u, 0x00000000u}, {0x994u, 0xFFFFFFFFu}, {0xC50u, 0x0700701Du},
    {0xC74u, 0x80190000u}, {0xE00u, 0x00000000u}, {0xE40u, 0x00000038u}};
/* The power chip's pins, not read in Linux: drive strength and mode. */
inline constexpr uint16_t kCodecPins[] = {0x0032u, 0x003Cu, 0x003Eu, 0x0040u,
                                          0x00DAu, 0x00DCu, 0x00E0u, 0x00E2u};
/* Where DL1 reads: start, position, last byte, each the upper half first. In Linux the ring was below 4 GB, ours is above: only
 * the upper halves tell the chip, and the reference says nothing about them. */
inline constexpr uint32_t kWhere[] = {0x050u, 0x054u, 0x058u, 0x05Cu, 0x060u, 0x064u};
template <class T, uint32_t n> constexpr uint32_t many(const T (&)[n]) noexcept {
    return n;
}

struct Snapshot {
    uint16_t codec[many(kLinuxCodec)], pins[many(kCodecPins)];
    uint32_t front[many(kLinuxFront)], where[many(kWhere)];

    /* After the sound: a line takes a while. */
    template <class Out> void tell(Out &out) const noexcept {
        uint32_t differ = 0u;
        const auto line = [&](const char *part, uint32_t reg, uint32_t now, uint32_t linux) {
            out.say("AUDIO TEST REGISTER: %s %x = %x%s, in Linux %x\n", part, reg, now,
                    now == linux ? "" : " DIFFERENT", linux);
            differ += now != linux;
        };
        for (uint32_t i = 0u; i < many(kLinuxCodec); ++i)
            line("codec", kLinuxCodec[i].reg, codec[i], kLinuxCodec[i].linux);
        for (uint32_t i = 0u; i < many(kLinuxFront); ++i)
            line("front end", kLinuxFront[i].reg, front[i], kLinuxFront[i].linux);
        for (uint32_t i = 0u; i < many(kCodecPins); ++i)
            out.say("AUDIO TEST REGISTER: pins %x = %x\n", uint32_t{kCodecPins[i]}, uint32_t{pins[i]});
        out.say("AUDIO TEST REGISTER: the ring starts at %x %x, now at %x %x, ends at %x %x\n", where[0],
                where[1], where[2], where[3], where[4], where[5]);
        out.say("AUDIO TEST REGISTERS: %u different from Linux\n", differ);
    }
};

} // namespace malum::mt6893_audio
