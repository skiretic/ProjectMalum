// SPDX-License-Identifier: MIT
#pragma once
/* Recording on the MT6893, from the built-in microphone to the ring in memory:
 *
 *   microphone -> MT6359 preamp, converter, uplink filter -> two lanes -> ADDA -> VUL12 -> memory
 *
 * The microphone and its supply are on only between start() and stop(). `Hw` is what mt6893_audio_path.hpp says.
 *
 * Registers, values and the order of the steps are from Linux (GPL-2.0), through a written description:
 * sound/soc/codecs/mt6359.c, and for measure_link() sound/soc/mediatek/mt8192/mt8192-mt6359-rt1015-rt5682.c. The
 * description gave the order as it is there, so this follows these files closely. To be rewritten from the facts
 * alone. */

#include "mt6893_audio_front.hpp"

namespace malum::mt6893_audio {

struct CodecWrite {
    uint16_t reg, mask, value, wait_us;
};

namespace codec {

template <class Put, uint32_t n> inline bool all(Put &put, const CodecWrite (&list)[n]) noexcept {
    for (const CodecWrite &w : list)
        if (!put(w.reg, w.mask, w.value, w.wait_us)) return false;
    return true;
}
/* What playback and recording both need: the digital part, the clocks, the global bias, the crystal's audio output. */
inline constexpr bool shared(uint16_t reg, uint16_t mask) noexcept {
    return (reg == 0x2388u && mask == 1u) || (reg == 0x2396u && (mask == 0x0080u || mask == 0x0005u)) ||
           (reg == 0x230Cu && (mask == 0x0002u || mask == 0x0004u)) || (reg == 0x2536u && mask == 1u) ||
           (reg == 0x25A2u && mask == 0x0010u) || (reg == 0x07A8u && mask == 0x2000u);
}
/* Off must not end half way: the rest is still worth writing. `keep`: the other direction runs, so leave the shared parts. */
template <class Put, uint32_t n>
inline bool every(Put &put, const CodecWrite (&list)[n], bool keep = false) noexcept {
    bool good = true;
    for (const CodecWrite &w : list)
        if (!keep || !shared(w.reg, w.mask)) good = put(w.reg, w.mask, w.value, w.wait_us) && good;
    return good;
}

} // namespace codec

inline constexpr uint32_t kPhases = 43u; /* settings of the delay of a lane's clock in the power chip */

/* Between the power chip and the ADDA each lane arrives with an unknown delay of its own. The power chip can send its lanes
 * a test pattern, and the ADDA counts the cycles until it arrives, for each phase of the sending clock. Where the count
 * changes, the clock's edge meets the data's; one phase before that is safe. */
struct Link {
    uint8_t phase[2] = {}, count[2] = {};
    bool measured = false;

    uint16_t phases() const noexcept { return static_cast<uint16_t>(phase[1] << 8 | phase[0]); }
    /* The lane that is ahead waits. */
    uint32_t delay() const noexcept {
        return count[0] >= count[1] ? static_cast<uint32_t>(count[0] - count[1]) << 12
                                    : static_cast<uint32_t>(count[1] - count[0]) << 12 | 1u << 8;
    }
};

/* `counts(phase, count)` measures both lanes at one phase; false if no answer came. */
template <class Counts> inline Link measure_link(Counts counts) noexcept {
    Link link{};
    bool found[2] = {};
    for (uint32_t phase = 0u; phase < kPhases && !(found[0] && found[1]); ++phase) {
        uint8_t now[2] = {};
        if (!counts(phase, now)) return {};
        for (uint32_t lane = 0u; lane < 2u; ++lane) {
            if (phase == 0u) link.count[lane] = now[lane];
            if (found[lane] || now[lane] == link.count[lane]) continue;
            found[lane] = true;
            link.phase[lane] = static_cast<uint8_t>(phase - 1u);
        }
    }
    if (!found[0] || !found[1]) return {};
    link.measured = true;
    return link;
}

namespace codec {

inline constexpr uint16_t kLinkTest = 0x23E4u, kLinkLoop = 0x8080u; /* the test pattern on both lanes */

inline constexpr CodecWrite kMeasureOn[] = {
    {0x00DCu, 0xFFFFu, 0x0FFEu, 0u},   {0x00DAu, 0xFFFFu, 0x0249u, 0u}, /* pins of both directions */
    {0x00E2u, 0xFFFFu, 0x0006u, 0u},   {0x00E0u, 0xFFFFu, 0x0001u, 0u},   {0x00E2u, 0xFFFFu, 0x0E00u, 0u},
    {0x00E0u, 0xFFFFu, 0x0200u, 0u},   {0x00E8u, 0xFFFFu, 0x003Fu, 0u},   {0x00E6u, 0xFFFFu, 0x0009u, 0u},
    {0x1C9Au, 0x0001u, 0x0001u, 240u}, {0x07A8u, 0x2000u, 0x2000u, 0u},   {0x25A2u, 0x0010u, 0x0000u, 0u},
    {0x2536u, 0x0001u, 0x0001u, 0u},   {0x230Cu, 0x0066u, 0x0000u, 250u}, {0x23CAu, 0xFFFFu, 0x0210u, 0u},
    {0x23E8u, 0xFF00u, 0x3800u, 0u},   {0x23E8u, 0xFF00u, 0x3900u, 0u},
};
inline constexpr CodecWrite kMeasureOff[] = {
    {kLinkTest, 0xFFFFu, 0x0000u, 0u}, {0x23E8u, 0xFF00u, 0x3000u, 0u}, {0x230Cu, 0x0066u, 0x0066u, 0u},
    {0x2536u, 0x0001u, 0x0000u, 0u},   {0x25A2u, 0x0010u, 0x0010u, 0u}, {0x07A8u, 0x2000u, 0x0000u, 0u},
    {0x00DCu, 0xFFFFu, 0x0FF8u, 0u},   {0x0088u, 0x0E00u, 0x0000u, 0u},
};

inline constexpr CodecWrite kUplinkOn[] = {
    {0x00E2u, 0xFFFFu, 0x0E00u, 0u}, /* pins */
    {0x00E0u, 0xFFFFu, 0x0200u, 0u},
    {0x00E8u, 0xFFFFu, 0x003Fu, 0u},
    {0x00E6u, 0xFFFFu, 0x0009u, 0u},
    {0x23FAu, 0x000Fu, 0x0000u, 0u}, /* both lanes from the left converter, analog input */
    {0x238Eu, 0x0002u, 0x0000u, 0u},
    {0x2508u, 0x00C0u, 0x0040u, 0u}, /* built-in microphone, through the preamp */
    {0x2508u, 0x6000u, 0x4000u, 0u},
    {0x1C9Au, 0x0001u, 0x0001u, 240u}, /* VAUD18 */
    {0x07A8u, 0x2000u, 0x2000u, 0u},
    {0x25A2u, 0x0010u, 0x0000u, 0u},
    {0x2536u, 0x0001u, 0x0001u, 0u},
    {0x2512u, 0x0001u, 0x0001u, 0u}, /* converter clock, 6.5 MHz */
    {0x2512u, 0x0018u, 0x0000u, 0u},
    {0x2512u, 0x0006u, 0x0000u, 0u},
    {0x2512u, 0x0060u, 0x0020u, 0u},
    {0x230Cu, 0x0004u, 0x0000u, 0u}, /* clocks */
    {0x230Cu, 0x0002u, 0x0000u, 250u},
    {0x23E0u, 0xFFF7u, 0x2062u, 0u},
    {0x23E0u, 0xFFF7u, 0x2060u, 0u},
    {0x23E0u, 0xFFF7u, 0x2061u, 0u},
    {0x23E2u, 0xFFFFu, 0x0100u, 0u},
    {0x2526u, 0xFFFFu, 0x0000u, 0u}, /* the microphone's own supply, 1.9 V */
    {0x2526u, 0xFFFFu, 0x0020u, 0u},
    {0x2524u, 0xFFFFu, 0x0004u, 0u},
    {0x2526u, 0x0001u, 0x0001u, 0u},
    {0x2396u, 0x003Du, 0x0000u, 0u}, /* power of the digital part */
    {0x2396u, 0x0080u, 0x0000u, 250u},
    {0x2388u, 0x0001u, 0x0001u, 0u},
    {0x2508u, 0x0004u, 0x0004u, 0u}, /* precharge, preamp, 24 dB, coupling, converter, end of the precharge */
    {0x2508u, 0x0001u, 0x0001u, 0u},
    {0x2508u, 0x0700u, 0x0400u, 0u},
    {0x2508u, 0x0002u, 0x0002u, 0u},
    {0x2508u, 0x1000u, 0x1000u, 100u},
    {0x2508u, 0x0004u, 0x0000u, 0u},
    {0x23CAu, 0xFFFFu, 0x0210u, 0u}, /* sender */
    {0x23E8u, 0xFF00u, 0x3800u, 0u},
    {0x23E8u, 0xFF00u, 0x3900u, 0u},
    {0x238Eu, 0x0001u, 0x0001u, 0u}, /* filter */
};
/* From any state. */
inline constexpr CodecWrite kUplinkOff[] = {
    {0x238Eu, 0x0001u, 0x0000u, 0u},   {0x23E8u, 0xFF00u, 0x3000u, 0u}, {0x2508u, 0x1000u, 0x0000u, 0u},
    {0x2508u, 0x0001u, 0x0000u, 0u},   {0x2508u, 0x0002u, 0x0000u, 0u}, {0x2508u, 0x0004u, 0x0000u, 250u},
    {0x2388u, 0x0001u, 0x0000u, 0u},   {0x2396u, 0x0080u, 0x0080u, 0u}, {0x2396u, 0x0038u, 0x0038u, 0u},
    {0x2396u, 0x0005u, 0x0005u, 250u}, {0x2526u, 0x0001u, 0x0000u, 0u}, {0x2526u, 0xFFFFu, 0x0000u, 0u},
    {0x23E0u, 0xFFF7u, 0x2060u, 0u},   {0x23E0u, 0xFFF7u, 0x2062u, 0u}, {0x230Cu, 0x0002u, 0x0002u, 0u},
    {0x230Cu, 0x0004u, 0x0004u, 0u},   {0x2512u, 0x0060u, 0x0000u, 0u}, {0x2512u, 0x0001u, 0x0000u, 0u},
    {0x2536u, 0x0001u, 0x0000u, 0u},   {0x25A2u, 0x0010u, 0x0010u, 0u}, {0x07A8u, 0x2000u, 0x0000u, 0u},
    {0x00E2u, 0xFFFFu, 0x0E00u, 0u},   {0x00E8u, 0xFFFFu, 0x003Fu, 0u}, /* pins as inputs */
    {0x0088u, 0xE000u, 0x0000u, 0u},   {0x008Eu, 0x0003u, 0x0000u, 0u},
};
inline constexpr CodecWrite kUplinkRunning[] = {
    {0x2508u, 0x77C7u, 0x5443u, 0u}, {0x2526u, 0xFFFFu, 0x0021u, 0u}, {0x238Eu, 0x0003u, 0x0001u, 0u},
    {0x2388u, 0x0001u, 0x0001u, 0u}, {0x2396u, 0x00BDu, 0x0000u, 0u}, {0x23E8u, 0xFF00u, 0x3900u, 0u},
    {0x2512u, 0x007Fu, 0x0021u, 0u},
};

} // namespace codec

template <class Hw> class Capture {
  public:
    constexpr Capture(Hw &hw, Front<Hw> &front) noexcept : hw_(hw), front_(front) {}

    /* Once, after Path::open() and before anything plays: measures the link, and leaves everything off. */
    bool open() noexcept {
        if (!front_.wake(kRecord)) return fail("no recording");
        front_.pins(kDataPins, true);
        front_.pins(kMicrophonePins, true);
        auto put = front_.put();
        bool good = codec::every(put, codec::kUplinkOff) && codec::all(put, codec::kMeasureOn);
        if (good) link_ = measure();
        good = codec::every(put, codec::kMeasureOff) && codec::every(put, codec::kUplinkOff) && good;
        front_.pins(kDataPins, false);
        rest_afe();
        if (!good) return fail("the codec does not answer");
        if (!link_.measured) hw_.say("the link's phases are not measured, going on with 0");
        opened_ = true;
        return true;
    }

    /* The stream runs into `ring`, 8 bytes a frame: the microphone on both channels. About 5 ms. */
    bool start(uint64_t ring, uint32_t bytes) noexcept {
        if (!opened_ || running_) return false;
        if (!usable_ring(ring, bytes)) return fail("bad ring");
        failed_ = false;
        if (!front_.wake(kRecord)) return fail("no recording");
        front_.pins(kMicrophonePins, true);
        front_.codec_used(kRecord, true);
        auto put = front_.put();
        if (!codec::all(put, codec::kUplinkOn) || !put(codec::kLinkTest, 0xFFFFu, link_.phases(), 0u))
            return give_up("the microphone does not start");
        afe_on(ring, bytes);
        ring_ = ring;
        bytes_ = bytes;
        running_ = true;
        front_.write(kAfeStreams, front_.read(kAfeStreams) | kVul12On);
        if (!front_.moves([this](uint32_t &now) noexcept { return position(now); }, last_))
            return give_up("the microphone's stream does not run");
        for (const CodecWrite &w : codec::kUplinkRunning) {
            uint16_t now = 0u;
            if (!hw_.pmic_read(w.reg, now) || (now & w.mask) != w.value)
                return give_up("the microphone is not as written", w.reg, now);
        }
        return true;
    }

    /* Bytes from the start of the ring that have arrived in memory. */
    bool position(uint32_t &at) noexcept {
        if (!running_) return false; /* the front end may have no clock */
        const uint32_t low = front_.read(kVul12Position), first = static_cast<uint32_t>(ring_);
        if (low - first >= bytes_) return false;
        at = low - first;
        return true;
    }

    /* Every 10 ms or so while it runs. False: it has failed and is off. */
    bool tick() noexcept {
        if (!running_) return false;
        uint32_t at = 0u;
        const bool good = position(at) && at != last_;
        last_ = at;
        still_ = good ? 0u : still_ + 1u;
        return still_ < 3u ||
               give_up("the microphone's stream stands still", kVul12Position, front_.read(kVul12Position));
    }

    void stop() noexcept {
        if (!running_) return;
        stop_stream();
        if (!codec_off()) hw_.say("the microphone did not go off in order");
        rest_afe();
    }

    /* For a halt: no DMA afterwards, without the power chip. */
    void quick_stop() noexcept {
        if (running_) stop_stream();
    }

    bool running() const noexcept { return running_; }
    bool failed() const noexcept { return failed_; }
    const Link &link() const noexcept { return link_; }

  private:
    bool fail(const char *why, uint32_t reg = ~0u, uint32_t value = 0u) noexcept {
        if (reg == ~0u)
            hw_.say(why);
        else
            hw_.say(why, reg, value);
        failed_ = true;
        return false;
    }
    bool give_up(const char *why, uint32_t reg = ~0u, uint32_t value = 0u) noexcept {
        stop_stream();
        (void)codec_off();
        rest_afe();
        return fail(why, reg, value);
    }
    void stop_stream() noexcept {
        front_.write(kAfeStreams, front_.read(kAfeStreams) & ~kVul12On);
        running_ = false;
        still_ = 0u;
    }
    bool codec_off() noexcept {
        auto put = front_.put();
        const bool good = codec::every(put, codec::kUplinkOff, front_.codec_shared(kRecord));
        front_.codec_used(kRecord, false);
        return good;
    }

    void receiver_on() noexcept {
        front_.change(Block::Afe, kReceiver, 0xFFu, kReceiverOff);
        front_.change(Block::Afe, kReceiver, 0xFFu, kReceiverOn);
    }

    Link measure() noexcept {
        auto put = front_.put();
        receiver_on();
        front_.change(Block::Topckgen, kPhaseMeter, 0xFFFFu, kPhaseMeterSetup);
        const Link found = measure_link([&](uint32_t phase, uint8_t (&count)[2]) noexcept {
            if (!put(codec::kLinkTest, 0xFFFFu, static_cast<uint16_t>(codec::kLinkLoop | phase << 8 | phase),
                     0u))
                return false;
            front_.change(Block::Topckgen, kPhaseMeter, kPhaseMeterRun, kPhaseMeterRun);
            constexpr uint32_t kBoth = kPhaseLane0 | kPhaseLane1;
            uint32_t state = 0u;
            for (uint32_t i = 0u; i < 100u && (state & kBoth) != kBoth; ++i) {
                hw_.wait_us(10u);
                state = hw_.read(Block::Topckgen, kPhaseCounts);
            }
            front_.change(Block::Topckgen, kPhaseMeter, kPhaseMeterRun, 0u);
            count[0] = static_cast<uint8_t>(state & 15u);
            count[1] = static_cast<uint8_t>(state >> 4 & 15u);
            return (state & kBoth) == kBoth;
        });
        front_.change(Block::Afe, kReceiver, 0xFFu, kReceiverOff);
        return found;
    }

    void afe_on(uint64_t ring, uint32_t bytes) noexcept {
        front_.gates(kGateUplink, false);
        front_.write(kO21Sources, kFromMicrophone);
        front_.write(kO22Sources, kFromMicrophone);
        const uint64_t last = ring + bytes - 1u;
        front_.write(kVul12StartHigh, static_cast<uint32_t>(ring >> 32));
        front_.write(kVul12Start, static_cast<uint32_t>(ring));
        front_.write(kVul12EndHigh, static_cast<uint32_t>(last >> 32));
        front_.write(kVul12End, static_cast<uint32_t>(last));
        front_.change(Block::Afe, kVul12Format, kVul12FormatMask, kDl1FormatValue | hw_.word_mode());
        for (const AfeWrite &w : kUplinkFilter)
            front_.write(w.reg, w.value);
        front_.write(kUplink, kUplinkValue);
        front_.change(Block::Afe, kDigitalMicrophone1, 1u, 0u);
        front_.change(Block::Afe, kDigitalMicrophone2, 1u, 0u);
        front_.converter_on();
        receiver_on();
        front_.write(kLink, kLinkProtocol2);
        if (link_.measured) {
            front_.write(kLink, kLinkProtocol2 | kLinkCalibrated);
            front_.change(Block::Afe, kLinkDelay, kLinkDelayMask, link_.delay());
        }
        front_.write(kUplink, kUplinkValue | 1u);
    }

    void rest_afe() noexcept {
        if (!front_.awake(kRecord)) return;
        front_.write(kUplink, kUplinkValue);
        hw_.wait_us(125u);
        front_.pins(kMicrophonePins, false);
        front_.rest(kRecord, kGateUplink);
    }

    Hw &hw_;
    Front<Hw> &front_;
    Link link_{};
    uint64_t ring_ = 0u;
    uint32_t bytes_ = 0u, last_ = 0u, still_ = 0u;
    bool opened_ = false, running_ = false, failed_ = false;
};

} // namespace malum::mt6893_audio
