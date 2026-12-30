// SPDX-License-Identifier: MIT
/* malum_audio_test=1 to 9: the hands-on audio test (mt6893_audio_steps.hpp) on the real hardware, or with malum_audio_sim=1
 * on none, to look at its text and timing in QEMU. There is no audio device for CoreAudio then. At its end the machine
 * restarts. */

#include <stdint.h>

#include "malum_platform.hpp"
#include "mt6893_audio_front.hpp"
#include "mt6893_audio_hw.hpp"
#include "mt6893_audio_jack_sim.hpp"
#include "mt6893_audio_steps.hpp"
#include "mt6893_audio_test.hpp"
#include "mt6893_guide.hpp"
#include "mt6893_safety.hpp"
#include "vma2_kpi.hpp"

extern "C" int kpi_reboot_kernel(int howto, const char *message);

namespace malum::mt6893_audio::test {
namespace {

constexpr uint32_t kStartMs = 45000u; /* the console is quiet by then */
constexpr uint32_t kFrameBytes = 8u, kRingBytes = kRingFrames * kFrameBytes;
constexpr IOOptionBits kPhysicallyContiguous = 0x10u;

uint32_t g_test = 0u, g_cap = 0u;
bool g_real = false;
/* Between the thread that plays and the guard's; all atomic. */
uint32_t g_beat = 0u;
bool g_sounds = false, g_silenced = false, g_over = false;

struct Memory {
    IOBufferMemoryDescriptor *descriptor = nullptr;
    int32_t *words = nullptr;
    uint64_t phys = 0u;

    /* Never given back: the test runs once. */
    bool make() noexcept {
        descriptor = kpi_IOBufferMemoryDescriptor_withOptions(kIODirectionInOut | kPhysicallyContiguous,
                                                              kRingBytes, 0x4000u);
        if (!descriptor) return false;
        words = static_cast<int32_t *>(kpi_IOBufferMemoryDescriptor_getBytesNoCopy(descriptor));
        auto *memory = reinterpret_cast<IOMemoryDescriptor *>(descriptor);
        if (!words || kpi_IOGeneralMemoryDescriptor_prepare(memory, kIODirectionInOut) != kIOReturnSuccess)
            return false;
        uint64_t length = 0u;
        phys = kpi_IOGeneralMemoryDescriptor_getPhysicalSegment(memory, 0u, &length, 0u);
        return phys != 0u && length >= kRingBytes && usable_ring(phys, kRingBytes);
    }
};

struct Common {
    Memory rings[2] = {};
    jack::Notes notes; /* on this thread's stack: the kext has little room for static data */
    int32_t *ring(bool record) noexcept { return rings[record].words; }
    void clean(bool record, uint32_t first, uint32_t count) noexcept {
        cpu_cache_clean_inv(rings[record].words + 2u * first, count * kFrameBytes);
    }
    void wrote(uint32_t first, uint32_t count) noexcept { clean(false, first, count); }
    void will_read(uint32_t first, uint32_t count) noexcept { clean(true, first, count); }
    void alive(bool sounds) noexcept {
        __atomic_store_n(&g_sounds, sounds, __ATOMIC_RELEASE);
        (void)__atomic_add_fetch(&g_beat, 1u, __ATOMIC_RELEASE);
    }
    bool silenced() noexcept { return __atomic_load_n(&g_silenced, __ATOMIC_ACQUIRE); }
    uint64_t now_us() noexcept { return now_usec(); }
    void sleep_ms(uint32_t ms) noexcept { kpi_IOSleep(ms); }
    void show(const char *big, const char *big2) noexcept {
        ++notes.step;
        mt6893_guide::banner(big);
        if (*big2 != '\0') mt6893_guide::banner(big2);
    }
    template <typename... Args> void say(const char *format, Args... args) noexcept { klog(format, args...); }
};

struct Real : Common {
    static hw::Stream stream(bool record) noexcept {
        return record ? hw::Stream::Microphone : hw::Stream::Speakers;
    }
    bool start(bool record) noexcept { return hw::start(stream(record), rings[record].phys, kRingBytes); }
    bool tick(bool record) noexcept { return hw::tick(stream(record)); }
    void stop(bool record) noexcept { hw::stop(stream(record)); }
    void rest() noexcept { hw::rest(); }
    bool quiesce() noexcept { return hw::quiesce(1000u); }
    bool position(bool record, uint32_t &frame) noexcept {
        uint32_t bytes = 0u;
        if (!hw::position(stream(record), bytes)) return false;
        frame = bytes / kFrameBytes;
        return true;
    }
    bool set_up_jack() noexcept { return hw::set_up_jack(); }
    bool look() noexcept { return hw::look_at_jack(); }
    bool reading(Reading &r) noexcept { return hw::reading(r); }
    bool monitors(Reading &r) noexcept { return hw::monitors(r); }
    bool snapshot(Snapshot &s) noexcept { return hw::snapshot(s); }
    bool amplifiers(uint32_t &now) noexcept { return hw::amplifiers(now); }
    void other_word(bool other) noexcept { hw::other_word(other); }
    void wall(uint32_t part) noexcept { hw::test_wall(part); }
    bool amplifier_state(AmplifierState &s) noexcept { return hw::amplifier_state(s); }
    jack::State plug() noexcept { return hw::plug(); }
};

/* The driver's plug detection on a simulated chip. */
struct SimulatedJack {
    static constexpr uint32_t kRegisters = 32u;
    jack::SimChip chip = jack::SimChip();
    jack::Notes *notes = nullptr;
    struct {
        uint16_t reg, value;
    } kept[kRegisters] = {};

    uint16_t *find(uint16_t reg) noexcept {
        for (auto &k : kept) {
            if (k.reg == 0u) k.reg = reg;
            if (k.reg == reg) return &k.value;
        }
        return nullptr;
    }
    bool pmic(uint16_t reg, uint16_t mask, uint16_t value) noexcept {
        uint16_t *const at = find(reg);
        if (!at) return false;
        *at = static_cast<uint16_t>((*at & ~mask) | value);
        chip.written(reg, *at);
        return true;
    }
    bool pmic_read(uint16_t reg, uint16_t &value) noexcept {
        const uint16_t *const at = find(reg);
        if (at) value = chip.read(reg, *at);
        return at != nullptr;
    }
    jack::Mode jack_mode() noexcept { return jack::Mode::Test; }
    bool ending() noexcept { return false; }
    void wait_us(uint32_t us) noexcept { kpi_IOSleep((us + 999u) / 1000u); }
    void say(const char *what) noexcept { klog("AUDIO TEST: %s\n", what); }
    void say(const char *what, uint32_t reg, uint32_t value) noexcept {
        klog("AUDIO TEST: %s: register %#x reads %#x\n", what, reg, value);
    }
    void say_jack(uint16_t state, uint16_t interrupt, uint16_t status, uint16_t kind, uint16_t control,
                  uint32_t repairs) noexcept {
        const uint32_t ms = static_cast<uint32_t>(now_usec() / 1000u);
        if (notes) notes->add(ms, state, repairs);
        klog("AUDIO TEST: the jack at %u ms: 26bc=%x 26ac=%x 2334=%x 26ba=%x 268a=%x, repairs %u\n", ms,
             state, interrupt, status, kind, control, repairs);
    }
};

/* Somebody who does what the panel says, two seconds later. */
struct Simulated : Common {
    uint64_t begun = 0u, asked = 0u, listening = 0u;
    uint32_t field = kGainFieldMax;
    SimulatedJack chip;
    jack::Watch<SimulatedJack> watch{chip};
    bool next = false;
    bool start(bool record) noexcept {
        (record ? listening : begun) = now_us();
        chip.notes = &notes;
        return record || (watch.set_up() && (watch.begin(), true));
    }
    bool tick(bool record) noexcept {
        if (now_us() - asked >= 2000000u && chip.chip.plugged() != next) chip.chip.plug(next);
        if (!record) (void)watch.follow();
        return true;
    }
    void stop(bool) noexcept {}
    void rest() noexcept {}
    bool quiesce() noexcept { return true; }
    bool position(bool record, uint32_t &frame) noexcept {
        frame = static_cast<uint32_t>((now_us() - (record ? listening : begun)) * 48u / 1000u % kRingFrames);
        return true;
    }
    bool set_up_jack() noexcept { return watch.set_up_again(); }
    bool look() noexcept { return tick(false); }
    void other_word(bool) noexcept {}
    void wall(uint32_t part) noexcept { field = kTestWalls[part]; }
    bool amplifier_state(AmplifierState &s) noexcept {
        s = {};
        return true;
    }
    bool monitors(Reading &r) noexcept { return reading(r); }
    bool amplifiers(uint32_t &now) noexcept {
        now = 0u;
        return true;
    }
    bool snapshot(Snapshot &s) noexcept {
        s = {};
        return true;
    }
    /* What the ring holds at the position; nothing of the real chip. */
    bool reading(Reading &r) noexcept {
        uint32_t at = 0u;
        (void)position(false, at);
        const uint32_t left = static_cast<uint32_t>(ring(false)[2u * at]),
                       right = static_cast<uint32_t>(ring(false)[2u * at + 1u]);
        r = {left,
             right,
             static_cast<uint32_t>(static_cast<int64_t>(static_cast<int32_t>(left)) * field >> 24),
             field,
             static_cast<uint16_t>((left >> 19 & 0xFFu) | (right >> 19 & 0xFFu) << 8),
             0u,
             0u,
             true};
        return true;
    }
    jack::State plug() noexcept { return watch.state(); }
    void show(const char *big, const char *big2) noexcept {
        Common::show(big, big2);
        const jack::State wanted = asked_for(big, big2);
        if (wanted != jack::State::Unknown) next = wanted == jack::State::Plugged;
        if (g_test == 2u && next && begun == 0u) chip.chip = jack::SimChip(true); /* in from the start */
        asked = now_us();
    }
};

template <class Out> void run() noexcept {
    Out out;
    if (!out.rings[0].make() || !out.rings[1].make()) {
        klog("AUDIO TEST: no memory\n");
        return;
    }
    hw::keep_jack_notes(&out.notes);
    Runner<Out> runner(out, g_cap);
    runner.run(kScripts[g_test - 1u]);
    hw::keep_jack_notes(nullptr);
    out.notes.tell([](const jack::Notes::Note &n) {
        klog("AUDIO TEST JACK: %u ms, step %u: 26bc=%x, repairs %u\n", n.ms, n.step, n.state, n.repairs);
    });
}

/* The gain field needs no lock, so whatever the other thread holds, this ends the sound. Then the amplifiers, for good.
 * True: it has fired. */
bool guard_turn(Guard &watch) noexcept {
    const bool sounds = __atomic_load_n(&g_sounds, __ATOMIC_ACQUIRE);
    if (!watch.hangs(__atomic_load_n(&g_beat, __ATOMIC_ACQUIRE), sounds, now_usec())) return false;
    if (g_real) hw::mute();
    const bool off = !g_real || mt6893_safety::amplifiers_off(1000u, true);
    __atomic_store_n(&g_silenced, true, __ATOMIC_RELEASE);
    klog("AUDIO TEST: THE TEST HANGS: silenced, amplifiers %s\n", off ? "off" : "NOT CONFIRMED OFF");
    return true;
}

void guard(void *) noexcept {
    Guard watch;
    while (!__atomic_load_n(&g_over, __ATOMIC_ACQUIRE) && !guard_turn(watch))
        kpi_IOSleep(100u);
}

void thread(void *) noexcept {
    kpi_IOSleep(kStartMs);
    klog("AUDIO TEST %u%s, at most %u of 65536\n", g_test, g_real ? "" : " (simulated)", g_cap);
    if (!kpi_IOCreateThread(guard, nullptr)) {
        klog("AUDIO TEST: no guard, no test\n");
        return;
    }
    if (g_real)
        run<Real>();
    else
        run<Simulated>();
    __atomic_store_n(&g_over, true, __ATOMIC_RELEASE);
    kpi_IOSleep(3000u);
    const int rc = kpi_reboot_kernel(0, "audio test"); /* the watchdog does it if this hangs */
    klog("AUDIO TEST: the restart was refused (%d)\n", rc);
}

} // namespace

bool start(uint32_t number, bool real, uint32_t cap) noexcept {
    if (number == 0u || number > kTests) {
        klog("AUDIO TEST: there is no test %u\n", number);
        return false;
    }
    g_test = number;
    g_real = real;
    g_cap = cap;
    return kpi_IOCreateThread(thread, nullptr) != nullptr;
}

} // namespace malum::mt6893_audio::test
