/* malum_audio_test=1 to 5: the hands-on audio test (mt6893_audio_steps.hpp) on the real hardware, or with malum_audio_sim=1
 * on none, to look at its text and timing in QEMU. There is no audio device for CoreAudio then. At its end the machine
 * restarts. */

#include <stdint.h>

#include "malum_platform.hpp"
#include "mt6893_audio_hw.hpp"
#include "mt6893_audio_steps.hpp"
#include "mt6893_audio_test.hpp"
#include "mt6893_guide.hpp"
#include "vma2_kpi.hpp"

extern "C" int kpi_reboot_kernel(int howto, const char *message);

namespace malum::mt6893_audio::test {
namespace {

constexpr uint32_t kStartMs = 45000u; /* the console is quiet by then */
constexpr uint32_t kFrameBytes = 8u, kRingBytes = kRingFrames * kFrameBytes;
constexpr IOOptionBits kPhysicallyContiguous = 0x10u;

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
        return phys != 0u && length >= kRingBytes;
    }
};

struct Common {
    Memory rings[2] = {};
    int32_t *ring(bool record) noexcept { return rings[record].words; }
    void clean(bool record, uint32_t first, uint32_t count) noexcept {
        cpu_cache_clean_inv(rings[record].words + 2u * first, count * kFrameBytes);
    }
    void wrote(uint32_t first, uint32_t count) noexcept { clean(false, first, count); }
    void will_read(uint32_t first, uint32_t count) noexcept { clean(true, first, count); }
    uint64_t now_us() noexcept { return now_usec(); }
    void sleep_ms(uint32_t ms) noexcept { kpi_IOSleep(ms); }
    void show(const char *big, const char *big2) noexcept {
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
    jack::State plug() noexcept { return hw::plug(); }
};

/* Somebody who does what the panel says, two seconds later. */
struct Simulated : Common {
    uint64_t begun = 0u, asked = 0u;
    jack::State now = jack::State::Empty, next = jack::State::Empty;
    bool start(bool) noexcept {
        begun = now_us();
        return true;
    }
    bool tick(bool) noexcept { return true; }
    void stop(bool) noexcept {}
    void rest() noexcept {}
    bool quiesce() noexcept { return true; }
    bool position(bool, uint32_t &frame) noexcept {
        frame = static_cast<uint32_t>((now_us() - begun) * 48u / 1000u % kRingFrames);
        return true;
    }
    jack::State plug() noexcept {
        if (now_us() - asked >= 2000000u) now = next;
        return now;
    }
    void show(const char *big, const char *big2) noexcept {
        Common::show(big, big2);
        const auto is = [big](const char *start) noexcept {
            for (const char *at = big; *start != '\0'; ++at, ++start)
                if (*at != *start) return false;
            return true;
        };
        if (is("PLUG") || is("HEADPHONES") || is("LEAVE")) next = jack::State::Plugged;
        if (is("PULL") || is("NOTHING")) next = jack::State::Empty;
        if (is("LEAVE")) now = next;
        asked = now_us();
    }
};

uint32_t g_test = 0u, g_cap = 0u;
bool g_real = false;

template <class Out> void run() noexcept {
    Out out;
    if (!out.rings[0].make() || !out.rings[1].make()) {
        klog("AUDIO TEST: no memory\n");
        return;
    }
    Runner<Out> runner(out, g_cap);
    runner.run(kScripts[g_test - 1u]);
}

void thread(void *) noexcept {
    kpi_IOSleep(kStartMs);
    klog("AUDIO TEST %u%s, at most %u of 65536\n", g_test, g_real ? "" : " (simulated)", g_cap);
    if (g_real)
        run<Real>();
    else
        run<Simulated>();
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
