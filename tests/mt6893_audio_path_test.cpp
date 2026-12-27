/* Host test of playback on the MT6893: mt6893_audio_path.hpp against a model of the AFE, its clocks and pins, the codec in
 * the power chip and the two speaker amplifiers. The model is built from the same register facts as the driver, so it
 * checks order, limits and error handling, not those facts. After every single access it looks for what must never be. */
#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>
#include <vector>

#define MALUM_HOST_TEST 1
#include "mt6893_audio_path.hpp"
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
    uint64_t now = 0, began = 0;
    uint32_t ops = 0, fault_at = ~0u, ons = 0, loudest = 0;
    Fault fault = Fault::None;
    bool confirmed = true, tuned = true, forbidden = false;
    std::string log;

    Model() {
        r(Block::Infra, 0x94) = r(Block::Infra, 0xAC) = ~0u;
        r(Block::Topckgen, 0x80) = 0x83000000u;
        r(Block::Topckgen, 0x90) = 0x00000081u;
        r(Block::Spm, kDomainState1) = r(Block::Spm, kDomainState2) = kDomainOn;
        r(Block::Afe, kAfeGates) = kGateAfe | kGateDownlink;
        r(Block::Afe, kGain) = 0xF74F0000u; /* what Linux leaves */
        r(Block::Gpio, 0x4A0) = 0x22345678u;
        r(Block::Pads, kPadDown) = 0xFFFFu;
        codec[0x2588] = 0x3AFF;
        codec[0x07A8] = 0xD7FF;
        codec[0x2396] = codec[0x230C] = 0x00FF;
        for (Chip &c : chips)
            c.regs[0] = kAmplifierId;
    }
    uint32_t &r(Block b, uint32_t reg) { return regs[static_cast<uint32_t>(b)][reg]; }

    /* The fault strikes at one operation, or from it on. */
    bool strikes(Fault once, Fault for_good) {
        ++ops;
        return (fault == once && ops == fault_at) || (fault == for_good && ops >= fault_at);
    }

    bool afe_runs() { return (r(Block::Afe, kAfeGates) & kGateAfe) == 0u; }
    bool amplifier_on() const {
        for (const Chip &c : chips)
            if (auto at = c.regs.find(1); at != c.regs.end() && at->second != 0u) return true;
        return false;
    }

    /* What must hold at every moment after open(). */
    void watch() {
        const uint32_t field = r(Block::Afe, kGain) >> 16;
        if (amplifier_on()) {
            CHECK(field <= kGainFieldMax);
            const uint32_t left = codec[kCodecGain] & 31u, right = codec[kCodecGain] >> 7 & 31u;
            CHECK(left >= kGainInUse && right >= kGainInUse);
            loudest = field > loudest ? field : loudest;
        }
        CHECK((codec[0x07A8] | 0x2000u) == 0xF7FFu); /* the crystal's other users */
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
            CHECK((r(Block::Spm, kDomainState1) & kDomainOn) != 0u);
            CHECK(reg == kAfeGates || afe_runs());
            if (reg == kDl1Position) {
                if (fault == Fault::Standstill && now >= fault_at) return r(b, kDl1Start) + 128u;
                return position();
            }
            if (reg == kGain && fault == Fault::StuckGain && now >= fault_at) return 0xF74F0000u;
            if (reg == kAfeState) return r(b, kAfeStreams) & 1u;
        }
        return r(b, reg);
    }
    void write(Block b, uint32_t reg, uint32_t v) {
        ++ops;
        if (b == Block::Afe) {
            CHECK((r(Block::Spm, kDomainState1) & kDomainOn) != 0u && (reg == kAfeGates || afe_runs()));
            CHECK(afe_write_allowed(reg, v));
            if (reg == kAfeStreams && (v & ~r(b, reg) & kDl1On)) {
                began = now;
                CHECK((r(b, kAfeGates) & kGateDownlink) == 0u && (r(b, kGain) == 0u));
            }
        }
        if (b == Block::Infra) {
            CHECK((reg == 0x8C && v == 1u << 25) || (reg == 0xA8 && v == 1u << 4));
            r(b, reg == 0x8C ? 0x94 : 0xAC) &= ~v;
        } else if (b == Block::Topckgen) {
            if (reg == 0x88 || reg == 0x98)
                r(b, reg - 8) &= ~v;
            else if (reg == 0x84)
                r(b, 0x80) |= v;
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
            CHECK(b != Block::Spm);
            r(b, reg) = v;
        }
        watch();
    }

    bool pmic(uint16_t reg, uint16_t mask, uint16_t value) {
        CHECK(mt6893_pmic::audio_write(reg, mask, value) && mt6893_pmic::write_allowed(reg, mask, value));
        if (strikes(Fault::Pmic, Fault::PmicForGood)) return false;
        if (reg == 0x2588 && fault == Fault::DeafCodec) return true;
        /* The amplifiers must not hear the codec go on or off. If they no longer answer, it is cut off from them first. */
        if (amplifier_on())
            CHECK(fault == Fault::BusForGood && ops > fault_at &&
                  ((reg == kCodecCore && mask == 0x0F00u && value == 0u) ||
                   (codec[kCodecCore] & 0x0F00u) == 0u));
        codec[reg] = static_cast<uint16_t>((codec[reg] & ~mask) | value);
        if (reg == 0x1C9A) codec[0x1C9E] = value;
        watch();
        return true;
    }
    bool pmic_read(uint16_t reg, uint16_t &value) {
        if (strikes(Fault::Pmic, Fault::PmicForGood)) return false;
        value = codec[reg];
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
    void wait_us(uint32_t us) { now += us; }
    void say(const char *what) { log += std::string(what) + "\n"; }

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
            CHECK((reg == 1 && value == 0) || mt6893_i2c::amplifier_write(t, 0x58, data, 2));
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
            for (const CodecWrite &w : kCodecRunning)
                CHECK((m_.codec[w.reg] & w.mask) == w.value);
            CHECK((m_.codec[0x258C] & 0x7000u) == 0u && (m_.codec[0x2396] & 0xC5u) == 0u &&
                  (m_.codec[0x230C] & 0x66u) == 0u);
        }
        Model &m_;
        Chip &c_;
    };
};

static void silent(Model &m) {
    if (!(m.fault == Fault::BusForGood && m.ops >= m.fault_at)) CHECK(!m.amplifier_on());
    CHECK((m.r(Block::Afe, kGain) >> 16) == 0u && (m.r(Block::Afe, kAfeStreams) & ~kAfeOn) == 0u);
}
static void asleep(Model &m) {
    silent(m);
    CHECK((m.r(Block::Afe, kAfeGates) & (kGateAfe | kGateDownlink)) == (kGateAfe | kGateDownlink));
    CHECK((m.r(Block::Topckgen, 0x80) & 1u << 31) != 0u && (m.r(Block::Gpio, 0x4B0) & 0xFFu) == 0u);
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
    Path<Model> path(m);
    CHECK(!path.start(kRing, kRingBytes)); /* not opened */
    CHECK(path.open());
    asleep(m);
    codec_off(m);
    for (int round = 0; round < 3; ++round) {
        const uint64_t before = m.now;
        CHECK(path.start(kRing, kRingBytes) && path.running() && m.amplifier_on());
        CHECK(!path.start(kRing, kRingBytes));                 /* once */
        CHECK(m.now - before < (round == 1 ? 5000u : 45000u)); /* the codec was still on */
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
        path.stop();
        silent(m);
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
        Path<Model> path(m);
        CHECK(path.open() && !path.start(ring, bytes) && path.failed());
        asleep(m);
    }
    { /* the safety layer has not switched the amplifiers off */
        Model m;
        m.confirmed = false;
        Path<Model> path(m);
        CHECK(!path.open() && !path.start(kRing, kRingBytes) && m.ops == 0u);
    }
    { /* no settings */
        Model m;
        m.tuned = false;
        Path<Model> path(m);
        CHECK(path.open() && !path.start(kRing, kRingBytes) && m.ons == 0u);
        asleep(m);
    }
    { /* the domain is off: not one access to the AFE, which the model would refuse */
        Model m;
        m.r(Block::Spm, kDomainState1) = 0u;
        Path<Model> path(m);
        CHECK(!path.open() && !path.start(kRing, kRingBytes));
    }
    { /* another chip, or none, on the bus */
        Model m;
        m.chips[1].regs[0] = 0x75u;
        Path<Model> path(m);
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
            Path<Model> path(m);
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
            Path<Model> path(m);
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
    Path<Model> path(m);
    CHECK(path.open());
    m.fault = Fault::DeafCodec;
    CHECK(!path.start(kRing, kRingBytes) && m.ons == 0u);
    asleep(m);
}

static void limits() {
    for (uint32_t gain = 0; gain < 0x10000u; ++gain) {
        CHECK(afe_write_allowed(kGain, gain << 16) == (gain <= 8000u));
        CHECK(!afe_write_allowed(kGain, gain << 16 | 1u));
    }
    CHECK(!afe_write_allowed(kDownlink, kDownlinkValue & ~2u)); /* no gain stage */
    for (const uint32_t reg : {0x1F0u, 0x190u, 0x194u, 0x114u}) /* tone generator, third DAC, uplink */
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

int main() {
    limits();
    plays();
    refuses();
    faults();
    while_playing();
    std::puts("mt6893 audio path: ok");
}
