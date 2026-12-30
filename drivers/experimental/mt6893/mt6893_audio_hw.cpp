// SPDX-License-Identifier: MIT
/* What mt6893_audio_path.hpp needs of the kernel: registers, the power chip, the amplifiers' bus.
 *
 * Sources of the hardware facts: mt6893_audio_afe.hpp, mt6893_audio_path.hpp. */

#include <stdint.h>

#include "malum_platform.hpp"
#include "mt6893_audio_hw.hpp"
#include "mt6893_audio_path.hpp"
#include "mt6893_audio_recording.hpp"
#include "mt6893_i2c.hpp"
#include "mt6893_pmic.hpp"
#include "mt6893_safety.hpp"
#include "vma2_kpi.hpp"

namespace malum::mt6893_audio::hw {
namespace {

constexpr const char *kNode = "/arm-io/mt6893-audio"; /* pack.py --speaker-tuning */

struct Kernel {
    class Amplifier {
      public:
        Amplifier(Kernel &, uint8_t address) noexcept
            : bus_(mt6893_i2c::Bus::I2c7, 200u), address_(address) {}
        bool read(uint8_t reg, uint8_t &value) noexcept { return bus_.read(address_, reg, &value, 1u); }
        bool write(uint8_t reg, uint8_t value) noexcept {
            const uint8_t data[2] = {reg, value};
            return bus_.write(address_, data, sizeof(data));
        }

      private:
        mt6893_i2c::Session bus_;
        uint8_t address_;
    };

    uint32_t read(Block block, uint32_t reg) noexcept { return regs[static_cast<uint32_t>(block)].rd32(reg); }
    void write(Block block, uint32_t reg, uint32_t value) noexcept {
        if (block == Block::Afe && !afe_write_allowed(reg, value) &&
            !(louder && afe_write_loud(reg, value)) && !(at_desktop && afe_write_speakers(reg, value)) &&
            !(speaker_test && afe_write_test(reg, value, field_wall))) {
            klog("[MT6893-AUDIO] BUG: %#x to AFE register %#x, not written\n", value, reg);
            return;
        }
        if (block == Block::Afe && reg == kGain && __atomic_load_n(&muted, __ATOMIC_ACQUIRE)) value = 0u;
        regs[static_cast<uint32_t>(block)].wr32(reg, value);
        if (block != Block::Afe || reg != kGain) return;
        platform::dsb_sy();                            /* as in mute(): one of the two sees the other */
        if (__atomic_load_n(&muted, __ATOMIC_SEQ_CST)) /* a panic just now */
            regs[static_cast<uint32_t>(block)].wr32(reg, 0u);
    }
    /* One session for each write: the safety layer needs the power chip, too. */
    bool pmic(uint16_t reg, uint16_t mask, uint16_t value) noexcept {
        mt6893_pmic::Session chip(200u);
        uint16_t now = 0u;
        const bool good = mask == 0xFFFFu ? chip.update(reg, mask, value)
                                          : chip.read(reg, now) && chip.update_from(now, reg, mask, value);
        if (!good) klog("[MT6893-AUDIO] codec register %#x, bits %#x: not set to %#x\n", reg, mask, value);
        return good;
    }
    bool pmic_read(uint16_t reg, uint16_t &value) noexcept {
        return mt6893_pmic::Session(200u).read(reg, value);
    }
    bool amplifiers_ready() noexcept { return mt6893_safety::amplifiers_confirmed(); }
    bool amplifiers_off() noexcept { return mt6893_safety::amplifiers_off(200u, false); }
    const uint8_t *tuning() noexcept { return have_tuning ? settings : nullptr; }
    uint32_t word_mode() noexcept { return other_word ? word ^ (kDl1WordTop ^ kDl1Word32) : word; }
    jack::Mode jack_mode() noexcept { return jack; }
    bool loud() noexcept { return louder; }
    bool desktop() noexcept { return at_desktop; }
    bool loud_plug(bool on) noexcept {
        if (!on) return mt6893_pmic::end_loud_headphones();
        mt6893_i2c::hold_amplifiers(true); /* lets "off" through */
        return amplifiers_off() && mt6893_pmic::allow_loud_headphones();
    }
    uint32_t wall() noexcept { return field_wall; }
    bool ending() const noexcept;
    uint64_t now_us() const noexcept { return now_usec(); }
    void wait_us(uint32_t us) noexcept {
        if (us >= 500u)
            kpi_IOSleep((us + 999u) / 1000u);
        else
            kpi_IODelay(us);
    }
    void say(const char *what) noexcept { klog("[MT6893-AUDIO] %s\n", what); }
    void say(const char *what, uint32_t reg, uint32_t value) noexcept {
        klog("[MT6893-AUDIO] %s: register %#x reads %#x\n", what, reg, value);
    }
    void say_jack(uint16_t state, uint16_t interrupt, uint16_t status, uint16_t kind, uint16_t control,
                  uint32_t repairs) noexcept {
        const uint32_t ms = static_cast<uint32_t>(now_usec() / 1000u);
        if (notes) notes->add(ms, state, repairs);
        klog("[MT6893-AUDIO] the jack at %u ms: 26bc=%x 26ac=%x 2334=%x 26ba=%x 268a=%x, repairs %u\n", ms,
             state, interrupt, status, kind, control, repairs);
    }

    jack::Notes *notes = nullptr; /* the hands-on test's */

    MmioRegion regs[kBlocks] = {};
    uint8_t settings[mt6893_i2c::kTuningBytes] = {};
    bool have_tuning = false;
    bool muted = false; /* atomic, for good */
    uint32_t word = kDl1Word32;
    bool other_word = false, louder = false, speaker_test = false, at_desktop = false;
    uint32_t field_wall = kGainFieldMax;
    jack::Mode jack = jack::Mode::Follow;
};

constinit Kernel g_kernel;
constinit Front<Kernel> g_front(g_kernel);
constinit Path<Kernel> g_path(g_kernel, g_front);
constinit Recording<Kernel> g_recording(g_kernel, g_front);
/* One lock for playback, recording, the plug detection and what they share, held from the first access of an operation to its last.
 * All of them read, change and write the same registers: 0x010 of the front end has the bits of both streams, and the power chip's
 * clocks and supplies serve both. Outside of it are only position(), which reads, and mute(), which writes the gain field whole. */
uint32_t g_taken = 0u;
bool g_open = false, g_microphone = false,
     g_ended = false; /* the last atomic: no start after the halt has begun */
uint64_t g_looked_us = 0u; /* atomic: the speakers' last start() or tick() that came to its end */
uint32_t g_alone_ms = 0u;  /* atomic */
bool Kernel::ending() const noexcept {
    return __atomic_load_n(&g_ended, __ATOMIC_ACQUIRE);
}
struct Ring {
    uint64_t phys = 0u; /* atomic, 0: not running */
    uint32_t bytes = 0u;
};
Ring g_rings[2] = {};
Ring &ring_of(Stream stream) noexcept {
    return g_rings[static_cast<uint32_t>(stream)];
}

class Turn {
  public:
    explicit Turn(uint32_t wait_ms = ~0u) noexcept {
        for (uint32_t waited = 0u; __atomic_exchange_n(&g_taken, 1u, __ATOMIC_ACQUIRE) != 0u; ++waited) {
            if (wait_ms != ~0u && waited >= wait_ms) return;
            kpi_IOSleep(1u);
        }
        held_ = true;
    }
    ~Turn() noexcept {
        if (held_) __atomic_store_n(&g_taken, 0u, __ATOMIC_RELEASE);
    }
    Turn(const Turn &) = delete;
    Turn &operator=(const Turn &) = delete;
    explicit operator bool() const noexcept { return held_; }

  private:
    bool held_ = false;
};

IORegistryEntry *node() noexcept {
    const IORegistryPlane *plane = kpi_IORegistryEntry_getPlane("IODeviceTree");
    return plane ? kpi_IORegistryEntry_fromPath(kNode, plane, nullptr, nullptr, nullptr) : nullptr;
}

/* What Linux and the boot chain have left, before the driver changes it. Only reads, and none of the front end, which may
 * have no clock. ffff: also a register that did not answer. */
void log_state_found() noexcept {
    constexpr uint16_t kCodec[] = {0x2588u, 0x260Cu, 0x1C9Au, 0x1C9Eu, 0x2396u,
                                   0x230Cu, 0x2528u, 0x252Cu, 0x268Au, 0x26BCu};
    uint16_t v[10] = {};
    static_assert(sizeof(v) == sizeof(kCodec));
    for (uint32_t i = 0u; i < 10u; ++i)
        if (!g_kernel.pmic_read(kCodec[i], v[i])) v[i] = 0xFFFFu;
    klog("[MT6893-AUDIO] found: 2588=%x 260c=%x 1c9a=%x 1c9e=%x 2396=%x 230c=%x\n", v[0], v[1], v[2], v[3],
         v[4], v[5]);
    klog("[MT6893-AUDIO] found: jack 2528=%x 252c=%x 268a=%x 26bc=%x\n", v[6], v[7], v[8], v[9]);
    klog("[MT6893-AUDIO] found: domain %x %x %x, protection %x, gates %x %x, clocks %x %x\n",
         g_kernel.read(Block::Spm, 0x16Cu), g_kernel.read(Block::Spm, 0x170u),
         g_kernel.read(Block::Spm, 0x354u), g_kernel.read(Block::Infra, 0x724u),
         g_kernel.read(Block::Infra, kAudioGates[0].state), g_kernel.read(Block::Infra, kAudioGates[1].state),
         g_kernel.read(Block::Topckgen, kAudioMuxes[0].state),
         g_kernel.read(Block::Topckgen, kAudioMuxes[1].state));
}

void take_tuning(IORegistryEntry *from) noexcept {
    OSObject *const property = kpi_IORegistryEntry_copyProperty(from, "speaker-tuning");
    if (!property) return;
    if (kpi_OSData_getLength(property) == sizeof(g_kernel.settings)) {
        mem_copy(g_kernel.settings, kpi_OSData_getBytesNoCopy(property), sizeof(g_kernel.settings));
        g_kernel.have_tuning = mt6893_i2c::set_amplifier_tuning(g_kernel.settings, sizeof(g_kernel.settings));
    }
    kpi_OSObject_release(property);
}

/* The link's meter at each phase, 0 to 42, a digit each, '-' without an answer. The second picture is with the clock as recording
 * uses it. Where the digit changes, the sender's edge passes the receiver's. */
void log_link(const mt6893_microphone::Lanes &link) noexcept {
    const auto line = [](const char *which, uint32_t lane, const mt6893_lanes::Lane &numbers) {
        char text[mt6893_lanes::steps + 1] = {};
        for (int i = 0; i < mt6893_lanes::steps; ++i)
            text[i] = numbers.number[i] <= 15u ? "0123456789abcdef"[numbers.number[i]] : '-';
        klog("[MT6893-AUDIO] the link, %s, lane %u: %s\n", which, lane, text);
    };
    line("plain clock", 0u, link.plain.lane0);
    line("plain clock", 1u, link.plain.lane1);
    line("inverted clock", 0u, link.inverted.lane0);
    line("inverted clock", 1u, link.inverted.lane1);
    klog("[MT6893-AUDIO] the link: the pictures %s, old results %u and %u; the choice: %s, phases %u and %u, "
         "room %u\n",
         link.differ ? "differ" : "are alike", link.stale_plain, link.stale_inverted,
         link.choice.measured ? "yes" : "no", link.choice.phase0, link.choice.phase1, link.choice.room);
    klog("[MT6893-AUDIO] the microphone's lanes: phases %u and %u, clock %s\n", link.used.phase0,
         link.used.phase1, link.used.measured ? "inverted" : "plain");
}

void forget(Stream stream) noexcept {
    __atomic_store_n(&ring_of(stream).phys, 0u, __ATOMIC_RELEASE);
}

} // namespace

bool open() noexcept {
    uint32_t mode = 1u;
    if (kpi_PE_parse_boot_argn("malum_audio_jack", &mode, sizeof(mode)) && mode <= 3u)
        g_kernel.jack = static_cast<jack::Mode>(mode);
    /* For headphones alone the image needs no speaker settings, and none are taken: without them nothing can switch the amplifiers on. */
    if (!headphones_only()) {
        IORegistryEntry *const from = node();
        if (!from) {
            klog("[MT6893-AUDIO] not this machine, or an image without --speaker-tuning\n");
            return false;
        }
        take_tuning(from);
        if (!g_kernel.have_tuning) {
            klog("[MT6893-AUDIO] the speaker settings of the image are not the known ones\n");
            return false;
        }
    } else { /* the lock first: from here on nothing can switch a speaker on */
        mt6893_i2c::forbid_amplifiers();
        klog("[MT6893-AUDIO] headphones only: %s\n",
             mt6893_i2c::amplifiers_forbidden() && !g_kernel.have_tuning
                 ? "the amplifiers are locked off until the next boot, and their settings are not taken"
                 : "THE AMPLIFIERS ARE NOT LOCKED");
    }
    uint32_t loud = 0u, test = 0u;
    if (!kpi_PE_parse_boot_argn("malum_audio_loud", &loud, sizeof(loud))) loud = 0u;
    if (!kpi_PE_parse_boot_argn("malum_audio_test", &test, sizeof(test))) test = 0u;
    g_kernel.speaker_test = test == 8u && g_kernel.jack == jack::Mode::Follow;
    g_kernel.at_desktop = test == 0u && g_kernel.jack == jack::Mode::Follow;
    if (g_kernel.at_desktop) mt6893_pmic::allow_loud_speakers();
    if (loud == 1u && g_kernel.at_desktop)
        g_kernel.louder = true; /* only while a plug is in: Path::plug_gain() */
    if (loud == 1u && test == 0u && headphones_only()) g_kernel.louder = mt6893_pmic::allow_loud_headphones();
    uint32_t word = 1u;
    if (kpi_PE_parse_boot_argn("malum_audio_word", &word, sizeof(word)) && word == 1u)
        g_kernel.word = kDl1WordTop;
    for (uint32_t i = 0u; i < kBlocks; ++i)
        if (!g_kernel.regs[i].map(kBlockInfo[i].phys, kBlockInfo[i].bytes)) {
            klog("[MT6893-AUDIO] could not map %#llx\n", kBlockInfo[i].phys);
            return false;
        }
    Turn turn;
    log_state_found();
    g_open = g_path.open();
    if (!g_open) return false;
    uint32_t choice = 0u; /* 1: record with the phases farthest from a change, not with the fixed ones */
    if (!kpi_PE_parse_boot_argn("malum_audio_phases", &choice, sizeof(choice))) choice = 0u;
    g_recording.phases_by_choice(choice == 1u);
    g_microphone = g_recording.open(); /* playing goes on without it */
    if (g_microphone) log_link(g_recording.link());
    return true;
}

/* The first starts after a boot, for the log: start() has just compared the codec with what it should be, and here is what the buffer and
 * the amplifiers say themselves. */
void log_start() noexcept {
    static constinit uint32_t told = 0u; /* under Turn */
    if (told == 3u) return;
    ++told;
    uint16_t gain = 0xFFFFu;
    uint32_t amplifiers = 0u;
    if (!g_kernel.pmic_read(kCodecGain, gain)) gain = 0xFFFFu;
    const bool known = g_path.amplifiers(amplifiers);
    klog("[MT6893-AUDIO] start %u: the codec reads as written, 260c=%x, amplifiers %x%s, gain field %x\n",
         told, gain, amplifiers, known ? "" : " NOT AS THEY SHOULD BE", g_kernel.read(Block::Afe, kGain));
}

bool has_microphone() noexcept {
    return g_microphone;
}

bool start(Stream stream, uint64_t phys, uint32_t bytes) noexcept {
    Turn turn;
    if (!g_open || __atomic_load_n(&g_ended, __ATOMIC_ACQUIRE)) return false;
    if (stream == Stream::Speakers ? !g_path.start(phys, bytes) : !g_recording.start(phys, bytes))
        return false;
    if (stream == Stream::Speakers) log_start();
    if (stream == Stream::Speakers) __atomic_store_n(&g_looked_us, now_usec(), __ATOMIC_RELEASE);
    ring_of(stream).bytes = bytes;
    __atomic_store_n(&ring_of(stream).phys, phys, __ATOMIC_RELEASE);
    return true;
}

bool position(Stream stream, uint32_t &at) noexcept {
    const Ring &ring = ring_of(stream);
    const uint64_t phys = __atomic_load_n(&ring.phys, __ATOMIC_ACQUIRE);
    if (phys == 0u) return false;
    const uint32_t reg = stream == Stream::Speakers ? kDl1Position : kVul12Position;
    const uint32_t offset = g_kernel.read(Block::Afe, reg) - static_cast<uint32_t>(phys);
    if (offset >= ring.bytes) return false;
    at = offset;
    return true;
}

bool tick(Stream stream, bool *stopped) noexcept {
    Turn turn;
    const bool runs = stream == Stream::Speakers ? g_path.running() : g_recording.running();
    if (stopped) *stopped = !runs;
    if (!runs) return false;
    const bool good = stream == Stream::Speakers ? g_path.tick() : g_recording.tick();
    if (!good) forget(stream);
    if (stream == Stream::Speakers) __atomic_store_n(&g_looked_us, now_usec(), __ATOMIC_RELEASE);
    return good;
}

void stop(Stream stream) noexcept {
    Turn turn;
    if (stream == Stream::Speakers)
        g_path.stop();
    else
        g_recording.stop();
    forget(stream); /* last: until here mute() may be needed */
}

bool headphones() noexcept {
    return !g_path.speaking();
}

void stay_quiet() noexcept {
    Turn turn;
    g_path.stay_quiet();
}

bool audible() noexcept {
    Turn turn;
    return g_path.audible();
}

bool loud() noexcept {
    return g_kernel.louder;
}

bool headphones_only() noexcept {
    return g_kernel.jack == jack::Mode::Headphones;
}

jack::State plug() noexcept {
    return g_path.plug();
}

jack::State glance_at_jack() noexcept {
    Turn turn;
    if (!g_open || __atomic_load_n(&g_ended, __ATOMIC_ACQUIRE)) return jack::State::Unknown;
    return g_path.glance();
}

bool look_at_jack() noexcept {
    Turn turn;
    if (!g_open || __atomic_load_n(&g_ended, __ATOMIC_ACQUIRE)) return false;
    g_path.look_at_jack();
    return true;
}

bool reading(Reading &r) noexcept {
    Turn turn;
    return g_path.reading(r);
}

bool monitors(Reading &r) noexcept {
    Turn turn;
    return g_path.monitors(r);
}

bool amplifiers(uint32_t &now) noexcept {
    Turn turn;
    return g_path.amplifiers(now);
}

void test_wall(uint32_t part) noexcept {
    Turn turn;
    g_kernel.field_wall = g_kernel.speaker_test && part < many(kTestWalls) ? kTestWalls[part] : kGainFieldMax;
}

bool amplifier_state(AmplifierState &s) noexcept {
    Turn turn;
    return g_path.amplifier_state(s);
}

bool snapshot(Snapshot &s) noexcept {
    Turn turn;
    return g_path.snapshot(s);
}

void other_word(bool other) noexcept {
    Turn turn;
    g_kernel.other_word = other;
}

void keep_jack_notes(jack::Notes *notes) noexcept {
    g_kernel.notes = notes;
}

bool set_up_jack() noexcept {
    Turn turn;
    if (__atomic_load_n(&g_ended, __ATOMIC_ACQUIRE)) return false;
    return g_path.set_up_jack();
}

void rest() noexcept {
    Turn turn;
    g_path.rest();
}

bool quiesce(uint32_t wait_ms) noexcept {
    __atomic_store_n(&g_ended, true, __ATOMIC_RELEASE);
    if (!g_open) return true;
    Turn turn(wait_ms);
    if (!turn) return false;
    g_path.quick_stop();
    g_recording.quick_stop();
    forget(Stream::Speakers);
    forget(Stream::Microphone);
    return true;
}

void check_alive() noexcept {
    if (__atomic_load_n(&ring_of(Stream::Speakers).phys, __ATOMIC_ACQUIRE) == 0u) return;
    const uint64_t looked = __atomic_load_n(&g_looked_us, __ATOMIC_ACQUIRE), now = now_usec();
    if (now < looked + kSilentMs * 1000ull) return;
    g_kernel.write(Block::Afe, kGain, 0u);
    __atomic_store_n(&g_looked_us, now, __ATOMIC_RELEASE); /* again after kSilentMs */
    const uint32_t ms = static_cast<uint32_t>((now - looked) / 1000u);
    if (ms > alone_ms()) __atomic_store_n(&g_alone_ms, ms, __ATOMIC_RELEASE);
    klog("[MT6893-AUDIO] NOBODY LOOKS AFTER THE SOUND for %u ms: the gain field to 0, it reads %#x\n", ms,
         g_kernel.read(Block::Afe, kGain));
}

uint32_t alone_ms() noexcept {
    return __atomic_load_n(&g_alone_ms, __ATOMIC_ACQUIRE);
}

void mute() noexcept {
    __atomic_store_n(&g_kernel.muted, true, __ATOMIC_RELEASE);
    platform::dsb_sy();
    /* Without a ring the front end may be without a clock, and there is nothing to be heard. */
    if (__atomic_load_n(&ring_of(Stream::Speakers).phys, __ATOMIC_ACQUIRE) != 0u)
        g_kernel.write(Block::Afe, kGain, 0u);
}

} // namespace malum::mt6893_audio::hw
