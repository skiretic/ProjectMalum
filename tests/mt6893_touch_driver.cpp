// SPDX-License-Identifier: MIT
/* Host test of the touchscreen and volume key drivers. The real mt6893_touch.cpp, mt6893_i2c.cpp and mt6893_buttons.cpp run against a
 * model of the clock gates, I2C0 with its DMA, the pins and the touch chip. The model is built from the same register
 * facts as the drivers, so it checks their logic, order and error handling, not those facts.
 *
 * Hardware facts: sources in boards/experimental/retroid-pocket-4-pro/kext/mt6893_touch.cpp and mt6893_buttons.cpp. */
#include <csetjmp>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <string>
#include <vector>

#include "vma2_kpi.hpp"

#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s\n%s", __FILE__, __LINE__, #cond, model::g_log.c_str());     \
            std::exit(1);                                                                                    \
        }                                                                                                    \
    } while (0)

namespace model {
std::string g_log;
uint32_t read(uint64_t pa);
void write(uint64_t pa, uint32_t value);
} // namespace model

namespace malum {
struct FakeMmio {
    uint64_t base = 0u;
    bool map(uint64_t pa, size_t) {
        base = pa;
        return true;
    }
    bool valid() const { return base != 0u; }
    uint32_t rd32(uint32_t off) const { return model::read(base + off); }
    void wr32(uint32_t off, uint32_t v) const { model::write(base + off, v); }
    uint16_t rd16(uint32_t off) const { return static_cast<uint16_t>(model::read(base + off)); }
    void wr16(uint32_t off, uint16_t v) const { model::write(base + off, v); }
};
} // namespace malum
#define MmioRegion FakeMmio
namespace malum::mt6893_unfreeze {
void pointer_to(uint32_t, uint32_t) noexcept {}
} // namespace malum::mt6893_unfreeze
#include "../drivers/experimental/mt6893/mt6893_i2c.cpp"
#include "../boards/experimental/retroid-pocket-4-pro/kext/mt6893_touch.cpp"

#include "../boards/experimental/retroid-pocket-4-pro/kext/mt6893_buttons.cpp"

using namespace malum;
using Bytes = std::vector<uint8_t>;

namespace model {

constexpr uint64_t kI2c = 0x11015000u, kDma = 0x11000080u, kInfra = 0x10001000u, kTop = 0x10000000u,
                   kGpio = 0x10005000u, kEint = 0x1000B000u, kKeypad = 0x10010000u, kGic = 0x0C000000u,
                   kWrap = 0x11008000u, kPads = 0x11F20000u, kRam = 0x1C0000000u;
alignas(16384) uint8_t g_ram[16384];

struct State {
    std::map<uint64_t, uint32_t> regs;
    uint64_t now_us = 0u, end_us = ~0ull;
    std::map<std::string, int> args;
    /* the chip */
    bool present = true, info = false, in_reset = false, bad_code = false;
    uint64_t ready_us = 0u;
    uint16_t pointer = 0u;
    Bytes more;          /* the frame's bytes behind the first seven */
    bool unread = false; /* a frame that was read must be acknowledged */
    uint32_t frames_read = 0u, acknowledged = 0u, resets = 0u, bus_fails = 0u;
    std::function<Bytes(uint64_t)> frame = [](uint64_t) { return Bytes{0, 0, 0, 0, 0, 0, 0xAB}; };
    uint64_t signal_us = ~0ull, fail_at_us = ~0ull;
    uint32_t fail_count = 0u;
    uint16_t events = 0u;
    uint64_t done_us = 0u;
    std::function<uint16_t(uint64_t)> keys = [](uint64_t) { return uint16_t{0xFFFF}; };
    std::vector<std::pair<uint64_t, Bytes>> reports;
    std::vector<std::pair<uint64_t, Bytes>> frames; /* of the trackpad */
    bool published = false;
    uint32_t timing = 0x1234u, low_timing = 0x56u; /* Linux's */
    bool powered = true;                           /* the chip's supply */
    uint32_t set_ups = 0u;
    bool set_up_fails = false; /* its clock does not start */
    uint8_t usage_page = 0u;   /* of the device: 1 a mouse, 0x0D a digitizer */
};
State g;
jmp_buf g_stop;
bool g_running;
uint64_t g_speed_ns; /* as logged */

uint32_t reg(uint64_t pa) {
    return g.regs[pa];
}
bool runs() {
    return (reg(kInfra + 0x90u) & 1u << 11) == 0u;
}

/* One transfer with a stop at its end. */
void transfer() {
    CHECK(reg(kI2c + 0x24u) == ((1u << 0) | (1u << 14)) && reg(kI2c + 0x18u) == 1u &&
          reg(kI2c + 0x34u) == 3u);
    CHECK(reg(kI2c + 0x20u) == g.timing && reg(kI2c + 0x2Cu) == g.low_timing); /* also after a reset */
    CHECK(reg(kDma + 8u) == 1u);
    const uint32_t slave = reg(kI2c + 4u), length = reg(kI2c + 0x14u);
    const bool receive = (slave & 1u) != 0u;
    CHECK(slave >> 1 == 0x1Au);
    CHECK((reg(kDma + 0x18u) & 1u) == (receive ? 1u : 0u));
    const uint64_t pa = static_cast<uint64_t>(reg(kDma + (receive ? 0x58u : 0x54u))) << 32 |
                        reg(kDma + (receive ? 0x20u : 0x1Cu));
    CHECK(reg(kDma + (receive ? 0x28u : 0x24u)) == length && length != 0u);
    CHECK(pa >= kRam && pa + length <= kRam + sizeof(g_ram));
    uint8_t *data = g_ram + (pa - kRam);
    g.regs[kDma + 8u] = 0u;
    g.done_us = g.now_us + 90u * (length + 1u);
    g.events = 1u;
    if (g.now_us >= g.fail_at_us) g.fail_at_us = ~0ull, g.bus_fails = g.fail_count;
    if (g.bus_fails != 0u || !g.present || !g.powered || g.in_reset || g.now_us < g.ready_us) {
        if (g.bus_fails != 0u) --g.bus_fails;
        g.events = 1u << 1;
        return;
    }
    if (receive) {
        Bytes out(length, 0u);
        if (g.pointer == 0xD000u) {
            CHECK(!g.info);
            out = g.frame(g.now_us / 1000u);
            g.more = Bytes(out.begin() + 7, out.end());
            out.resize(7u);
            g.unread = true;
            ++g.frames_read;
        } else if (g.pointer == 0xD007u) {
            CHECK(g.unread && !g.more.empty());
            out = g.more;
            out.resize(21u, 0u); /* what is behind a shorter frame */
        } else if (g.info && g.pointer == 0xD1FCu && !g.bad_code) {
            out = {0x11, 0x22, 0xCA, 0xCA};
        } else if (g.info && g.pointer == 0xD208u) {
            out = {3, 0, 0, 1};
            if (g.args.count("malum_i2c_speed") != 0u) out.resize(length); /* it reads 1 and 8 */
        }
        CHECK(out.size() == length);
        std::memcpy(data, out.data(), length);
        return;
    }
    CHECK(length >= 2u && data[0] >= 0xD0u); /* never the commands that overwrite the firmware */
    g.pointer = static_cast<uint16_t>(data[0] << 8 | data[1]);
    if (g.pointer == 0xD101u) g.info = true;
    if (g.pointer == 0xD109u) g.info = false;
    if (g.pointer == 0xD000u && length == 2u) CHECK(!g.unread);
    if (length == 3u) {
        CHECK(g.pointer == 0xD000u && data[2] == 0xABu && g.unread);
        g.unread = false;
        ++g.acknowledged;
    }
}

uint32_t read(uint64_t pa) {
    if (pa >= kI2c && pa < kI2c + 0x1000u) CHECK(runs()); /* reading a stopped block would hang the bus */
    /* The driver spins for 10 us between two looks, which is no time in this model. */
    if (pa == kI2c + 0x0Cu && g.args.count("malum_i2c_speed") != 0u) g.now_us += 10u;
    if (pa == kI2c + 0x0Cu) return g.now_us >= g.done_us ? g.events : 0u;
    if (pa == kI2c + 0x24u) return g.now_us >= g.done_us ? 0u : reg(pa); /* falls at the end */
    if (pa == kEint && g.now_us >= g.signal_us) g.signal_us = ~0ull, g.regs[kEint] |= 1u << 21;
    if (pa == kKeypad + 4u) return g.keys(g.now_us / 1000u);
    return reg(pa);
}

void write(uint64_t pa, uint32_t value) {
    const auto change = [&](uint64_t target, bool set) {
        g.regs[target] = set ? g.regs[target] | value : g.regs[target] & ~value;
    };
    if (pa >= kI2c && pa < kI2c + 0x1000u) {
        CHECK(runs());
        if (pa == kI2c + 0x0Cu) {
            if (g.now_us >= g.done_us) g.events &= static_cast<uint16_t>(~value);
            return;
        }
        g.regs[pa] = value;
        if (pa == kI2c + 0x24u && value != 0u) transfer();
        if (pa == kI2c + 0x50u && value != 0u)
            g.regs[kI2c + 0x20u] = g.regs[kI2c + 0x2Cu] = 0u; /* loses the timing */
        return;
    }
    if (pa >= kDma && pa < kDma + 0x80u) {
        g.regs[pa] = pa == kDma + 0x0Cu ? value & ~1u : value; /* the gentle reset ends by itself */
        if (pa == kDma + 0x0Cu && value != 0u) g.regs[kDma + 8u] = 0u;
        return;
    }
    if (pa == kWrap + 0xE04u) { /* the second clock gate */
        if (!g.set_up_fails) change(kWrap + 0xE00u, false);
        return;
    }
    if (pa >= kPads && pa < kPads + 0x1000u) {
        g.regs[pa] = value;
        return;
    }
    if (pa == kInfra + 0x84u) return change(kInfra + 0x90u, false);
    if (pa >= kInfra && pa < kInfra + 0x1000u) return;
    if (pa >= kTop && pa < kTop + 0x1000u) return;
    if (pa == kGpio + 0x490u) { /* the bus is set up: function 1 for its two pins, the others stay */
        CHECK(value == ((reg(pa) & ~(0xFFu << 16)) | 0x11u << 16));
        g.regs[pa] = value;
        g.timing = 0x13Bu, g.low_timing = 0x7Fu;
        ++g.set_ups;
        return;
    }
    if (pa >= kGpio && pa < kGpio + 0x1000u) { /* else only the chip's reset */
        CHECK(value == 1u << 20);
        if (pa == kGpio + 0x108u)
            g.in_reset = true, g.info = g.unread = false;
        else if (pa == kGpio + 0x104u)
            g.in_reset = false, g.ready_us = g.now_us + 40000u, ++g.resets;
        else
            CHECK(pa == kGpio + 0x004u);
        return;
    }
    if (pa >= kEint && pa < kEint + 0x1000u) { /* only this pin */
        CHECK(value == 1u << 21);
        if (pa == kEint + 0x040u)
            change(kEint, false);
        else
            CHECK(pa == kEint + 0x1C0u || pa == kEint + 0x380u);
        return;
    }
    if (pa >= kKeypad && pa < kKeypad + 0x1000u) {
        g.regs[pa] = value;
        return;
    }
    CHECK(pa == kGic + 0x180u + 4u * (144u / 32u) && value == 1u << (144u % 32u));
}

void set_up() {
    g = State{};
    g.args = {{"malum_touch", 1}, {"malum_buttons", 1}};
    g_log.clear();
    mt6893_touch::g_counts = {};
    mt6893_touch::g_stop = mt6893_touch::g_running = false;
    mt6893_i2c::g_state = {};
    g.regs[kWrap + 0xE00u] = 1u;
    std::memset(g_ram, 0, sizeof(g_ram));
    g.regs[kInfra + 0x90u] = 1u << 11; /* Linux stopped the clock */
    g.regs[kI2c + 0x20u] = 0x1234u;
    g.regs[kI2c + 0x2Cu] = 0x56u;
    g.regs[kGpio + 0x490u] = 0x33110022u;
    g.regs[kGpio + 0x100u] = 1u << 20;
    g.regs[kGpio + 0x200u] = 1u << 21;
    g.regs[kKeypad + 0x18u] = 0x400u;
    g.regs[kKeypad + 0x24u] = 1u;
}

/* Runs a driver's thread until the time is over or it ends by itself; true: it ended. */
bool run(void (*start)(), uint64_t ms) {
    g.end_us = g.now_us + ms * 1000u;
    g_running = true;
    if (setjmp(g_stop) == 0) {
        start();
        g_running = false;
        return true;
    }
    g_running = false;
    return false;
}

/* A finger from one time to another, at a place of the panel. */
Bytes finger(int panel_x, int y) {
    const int x = 749 - panel_x;
    return {0x16,
            static_cast<uint8_t>(x >> 4),
            static_cast<uint8_t>(y >> 4),
            static_cast<uint8_t>((x & 15) << 4 | (y & 15)),
            40,
            1,
            0xAB};
}
/* Several of them, each like the one of finger(). */
Bytes fingers(std::vector<std::pair<int, int>> at) {
    Bytes out;
    for (size_t i = 0u; i < at.size(); ++i) {
        Bytes one = finger(at[i].first, at[i].second);
        one[0] = static_cast<uint8_t>((i + 1u) << 4 | 6u);
        one[5] = static_cast<uint8_t>(at.size());
        out.insert(out.end(), one.begin(), one.begin() + (i == 0u ? 7 : 5));
    }
    if (at.size() > 1u) out.push_back(0xAB);
    return out;
}
const Bytes kNobody = {0, 0, 0, 0, 0, 0, 0xAB};

} // namespace model

/* --- What the kernel gives ----------------------------------------------------------------------------------------- */

namespace malum::mt6893_sd {
bool supply_touchscreen() noexcept { /* mt6893_sd_driver.cpp runs the real one */
    CHECK(model::g.resets == 0u);    /* before the chip's reset */
    return model::g.powered = model::g.args.count("no_supply") == 0u;
}
} // namespace malum::mt6893_sd
namespace malum::mt6893_guide {
bool enabled() noexcept {
    return false;
}
void touch_report(uint8_t, int32_t, int32_t) noexcept {}
void volume_keys(uint8_t) noexcept {}
} // namespace malum::mt6893_guide

namespace malum::mt6893_hid {
bool publish(Device &d, IOService *) noexcept {
    if (std::strcmp(d.transport, "FIFO") == 0) {
        uint8_t size[32] = {};
        CHECK(d.feature(0xD9u, size, sizeof(size)) == 17u && d.feature(0xD9u, size, 16u) == 0u);
        return !model::g.args.count("no_trackpad");
    }
    model::g.published = true;
    model::g.usage_page = d.descriptor[1];
    return true;
}
IOReturn deliver(const Device &d, const void *report) noexcept {
    const auto *bytes = static_cast<const uint8_t *>(report);
    model::g.reports.push_back({model::g.now_us / 1000u, Bytes(bytes, bytes + d.report_bytes)});
    return kIOReturnSuccess;
}
IOReturn deliver(const Device &d, const void *report, uint32_t length) noexcept {
    const auto *bytes = static_cast<const uint8_t *>(report);
    CHECK(length <= d.report_bytes);
    model::g.frames.push_back({model::g.now_us / 1000u, Bytes(bytes, bytes + length)});
    return kIOReturnSuccess;
}
IOReturn deliver_change(const Device &d, const void *report) noexcept {
    const auto *bytes = static_cast<const uint8_t *>(report);
    const Bytes now(bytes, bytes + d.report_bytes);
    if (now == (model::g.reports.empty() ? Bytes(d.report_bytes, 0u) : model::g.reports.back().second))
        return kIOReturnSuccess;
    return deliver(d, report);
}
void print_event_drivers(const char *) noexcept {}
IOService *find_node(const char *path) noexcept {
    return std::strstr(path, "-test") ? nullptr : reinterpret_cast<IOService *>(1);
}
int number_arg(const char *name, int fallback) noexcept {
    return model::g.args.count(name) ? model::g.args[name] : fallback;
}
uint32_t picture_quarters() noexcept {
    return static_cast<uint32_t>(number_arg("malum_rotate", 0)) / 90u;
}
} // namespace malum::mt6893_hid

extern "C" {
void malum_darwin_iolog_tramp(const char *fmt, const uint64_t *args, size_t count) {
    model::g_log += fmt;
    if (std::strstr(fmt, "speed: %u ns") && count >= 2u) model::g_speed_ns = args[1];
}
void kpi_IODelay(unsigned us) {
    model::g.now_us += us;
}
void kpi_IOSleep(unsigned ms) {
    model::g.now_us += ms * 1000u;
    if (model::g_running && model::g.now_us >= model::g.end_us) longjmp(model::g_stop, 1);
}
void kpi_clock_get_uptime(uint64_t *t) {
    *t = model::g.now_us;
}
void kpi_absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns) {
    *ns = t * 1000u;
}
void *kpi_IOCreateThread(IOThreadFunc entry, void *arg) {
    entry(arg);
    return arg ? arg : &model::g;
}
int kpi_PE_parse_boot_argn(const char *name, void *value, int size) {
    if (std::strcmp(name, "malum_i2c_speed") != 0 || model::g.args.count(name) == 0u) return 0;
    std::memcpy(value, &model::g.args[name], static_cast<size_t>(size));
    return 1;
}
uintptr_t kpi_ml_io_map(uint64_t pa, uint64_t) {
    return reinterpret_cast<uintptr_t>(model::g_ram) + (pa - model::kRam);
}
IOBufferMemoryDescriptor *kpi_IOBufferMemoryDescriptor_withOptions(IOOptionBits, size_t, size_t) {
    return reinterpret_cast<IOBufferMemoryDescriptor *>(model::g_ram);
}
void *kpi_IOBufferMemoryDescriptor_getBytesNoCopy(IOBufferMemoryDescriptor *) {
    return model::g_ram;
}
IOReturn kpi_IOGeneralMemoryDescriptor_prepare(IOMemoryDescriptor *, IODirection) {
    return kIOReturnSuccess;
}
IOReturn kpi_IOGeneralMemoryDescriptor_complete(IOMemoryDescriptor *, IODirection) {
    return kIOReturnSuccess;
}
addr64_t kpi_IOGeneralMemoryDescriptor_getPhysicalSegment(IOMemoryDescriptor *, IOByteCount, IOByteCount *n,
                                                          IOOptionBits) {
    *n = sizeof(model::g_ram);
    return model::kRam;
}
void kpi_OSObject_release(const OSObject *) {}
}

static mt6893_touch::Counts &counts() {
    return mt6893_touch::g_counts;
}
static bool logged(const char *text) {
    return model::g_log.find(text) != std::string::npos;
}

int main() {
    using namespace model;
    const auto touch = [](uint64_t ms) { return run(mt6893_touch::start, ms); };
    const auto pressed = [](const Bytes &r) { return (r[0] & 1u) != 0u; };

    /* A tap in the middle of the right half in landscape, then a drag, in a picture that is upright there. */
    set_up();
    g.frame = [](uint64_t t) {
        if (t >= 1000u && t < 1100u) return finger(374, 1000);
        if (t >= 2000u && t < 2500u) return finger(374, 200 + static_cast<int>(t - 2000u));
        return kNobody;
    };
    CHECK(!touch(4000u));
    CHECK(g.published && g.resets == 1u && logged("chip found") && !g.info && g.set_ups == 0u);
    CHECK(g.frames_read == g.acknowledged || g.frames_read == g.acknowledged + 1u);
    CHECK(g.frames_read < 250u); /* the bus rests when nobody touches: 10 looks a second */
    uint32_t presses = 0u;
    for (size_t i = 1u; i < g.reports.size(); ++i)
        presses += pressed(g.reports[i].second) && !pressed(g.reports[i - 1u].second);
    CHECK(presses == 2u && g.reports.back().second[0] == 0u);
    CHECK(g.reports[0].first >= 1000u && g.reports[0].first < 1130u);
    const Bytes &first = g.reports[0].second;
    CHECK((first[1] | first[2] << 8) == 1000 * 32767 / 1333 &&
          (first[3] | first[4] << 8) == 375 * 32767 / 749);

    CHECK(g.usage_page == 1u); /* a mouse: that works in macOS */
    CHECK(g_speed_ns == 0u);

    /* The time for each byte, 90 us here. The driver looks every 10 us. */
    set_up();
    g.args["malum_i2c_speed"] = 1;
    CHECK(!touch(1000u) && g.published && g.resets == 1u && logged("chip found") && !g.info);
    CHECK(g_speed_ns > 88500u && g_speed_ns < 91500u);

    /* Without Linux: no timing, or another function of the pins. The bus is set up once, or the driver stays off. */
    for (const uint32_t what : {0u, 1u, 2u, 3u}) {
        set_up();
        if (what == 0u) g.regs[kI2c + 0x20u] = 0u;
        if (what == 1u) g.regs[kI2c + 0x2Cu] = 0u;
        if (what >= 2u) g.regs[kGpio + 0x490u] = 0x33000022u;
        g.set_up_fails = what == 3u;
        CHECK(touch(1000u) == (what == 3u) && g.published == (what != 3u) && g.set_ups == 1u);
    }
    for (const int mode : {2, 3}) {
        set_up();
        g.args["malum_touch"] = mode;
        CHECK(!touch(1000u) && g.published && g.usage_page == (mode == 3 ? 0x0Du : 1u));
    }

    /* Two fingers: read whole, every frame acknowledged once, to the trackpad only; with malum_touch=2, or if macOS did not
     * take the trackpad, the first one stays a mouse. */
    for (const int mode : {1, 2, 0}) {
        set_up();
        if (mode == 2) g.args["malum_touch"] = 2;
        if (mode == 0) g.args["no_trackpad"] = 1;
        g.frame = [](uint64_t t) {
            const int y = 300 + static_cast<int>(t) - 1000;
            return t >= 1000u && t < 1500u
                       ? fingers({{300, y}, {400, y + 200}, {500, y + 400}, {600, y}, {200, y}})
                       : kNobody;
        };
        CHECK(!touch(2000u));
        CHECK(g.frames_read >= g.acknowledged && counts().several > 40u && counts().bus_errors == 0u);
        uint32_t with_button = 0u;
        for (const auto &r : g.reports)
            with_button += r.second[0] & 3u;
        CHECK((with_button == 0u) == (mode == 1) && g.frames.empty() == (mode != 1));
        if (mode == 1) CHECK(g.frames[0].second.size() == 49u && g.frames.back().second.size() == 4u);
    }

    /* The chip's signal is noticed at once, without the slow look: a short pulse in the latch, or a level that stays. */
    set_up();
    g.signal_us = 1003000u;
    g.frame = [](uint64_t t) { return t >= 1003u && t < 1040u ? finger(1, 1) : kNobody; };
    CHECK(!touch(1500u) && g.reports[0].first < 1025u && counts().signals == 1u && counts().slow_finds == 0u);
    set_up();
    g.regs[kGpio + 0x200u] = 0u;
    g.frame = [](uint64_t t) { return t >= 1003u && t < 1040u ? finger(1, 1) : kNobody; };
    CHECK(!touch(1500u) && g.reports[0].first < 1025u && counts().lows == 1u && counts().slow_finds == 0u);

    /* The chip goes silent with a finger down in a drag: let go after a second. */
    set_up();
    g.frame = [](uint64_t t) {
        if (t < 1000u) return kNobody;
        return t < 1200u ? finger(300, static_cast<int>(t - 800u)) : Bytes{0, 0, 0, 0, 0, 0, 0};
    };
    CHECK(!touch(4000u));
    CHECK(g.reports.back().second[0] == 0u && g.reports.back().first > 2100u &&
          g.reports.back().first < 2300u);

    /* A few bus errors do no harm; many in a row start the chip again, and it works on. */
    for (const uint32_t errors : {3u, 12u}) {
        set_up();
        g.fail_at_us = 1000000u, g.fail_count = errors;
        g.frame = [](uint64_t t) { return t >= 3000u && t < 3100u ? finger(5, 5) : kNobody; };
        CHECK(!touch(4000u) && counts().bus_errors >= 3u && g.reports.size() == 4u);
        CHECK(errors == 3u ? g.resets == 1u : g.resets >= 2u);
    }
    set_up();
    g.bus_fails = 2u; /* the first attempt to start it fails, the second works */
    CHECK(!touch(1000u) && g.resets == 2u && logged("chip found"));

    /* No chip, a wrong chip, no supply, a bus that cannot be set up, other pins, switched off: nothing is published. */
    const std::function<void()> broken[] = {[] { g.present = false; },
                                            [] { g.bad_code = true; },
                                            [] { g.args["no_supply"] = 1; },
                                            [] { g.regs[kI2c + 0x20u] = 0u, g.set_up_fails = true; },
                                            [] { g.regs[kGpio + 0x490u] = 0u, g.set_up_fails = true; },
                                            [] { g.regs[kGpio + 0x320u] = 1u << 16; },
                                            [] { g.args.erase("malum_touch"); }};
    for (const auto &breaks : broken) {
        set_up();
        breaks();
        CHECK(touch(5000u) && !g.published && g.reports.empty());
        CHECK(logged("off"));
    }
    CHECK(g.regs[kInfra + 0x90u] == 1u << 11 && g.resets == 0u); /* off: not a register was written */

    /* The chip disappears while it is in use: tried again a few times, then left alone, with the finger up. */
    set_up();
    g.frame = [](uint64_t t) {
        if (t >= 1300u) g.present = false;
        return t >= 1000u ? finger(300, static_cast<int>(t - 900u)) : kNobody;
    };
    CHECK(touch(60000u) && logged("given up") && g.resets == 4u && g.reports.back().second[0] == 0u);

    /* A halt: the thread ends before its next use of the bus. */
    set_up();
    g.frame = [](uint64_t t) {
        if (t >= 500u) CHECK(!mt6893_touch::quiesce(0u));
        return kNobody;
    };
    CHECK(touch(2000u) && g.now_us < 800000u && mt6893_touch::quiesce(0u));

    /* Nothing but the seven messages goes to the chip, and nothing to another address. */
    const auto allowed = [](uint8_t address, const Bytes &b) {
        return mt6893_i2c::write_allowed(mt6893_i2c::Bus::I2c0, address, b.data(),
                                         static_cast<uint32_t>(b.size()));
    };
    uint32_t two = 0u, three = 0u;
    for (uint32_t v = 0u; v < 0x10000u; ++v) {
        const Bytes b = {static_cast<uint8_t>(v >> 8), static_cast<uint8_t>(v)};
        two += allowed(0x1Au, b);
        CHECK(b[0] == 0xD0u || b[0] >= 0xD1u || !allowed(0x1Au, b));
        for (uint32_t last = 0u; last < 256u; ++last)
            three += allowed(0x1Au, {b[0], b[1], static_cast<uint8_t>(last)});
    }
    CHECK(two == 6u && three == 1u && !allowed(0x1Bu, {0xD0u, 0u}) && !allowed(0x1Au, {0xD0u}));
    set_up();
    {
        const uint8_t overwrite[2] = {0xA0u, 0x01u};
        mt6893_i2c::Session bus(mt6893_i2c::Bus::I2c0);
        CHECK(bus.ready() && !bus.write(0x1Au, overwrite, 2u) && logged("not sent") && g.events == 0u);
    }

    /* Volume keys, with a glitch in between. */
    const auto buttons = [](uint64_t ms) { return run(mt6893_buttons::start, ms); };
    set_up();
    g.keys = [](uint64_t t) {
        return static_cast<uint16_t>(t >= 500u && t < 700u    ? 0xFFFEu
                                     : t >= 900u && t < 1000u ? 0xFFFDu
                                                              : 0xFFFFu);
    };
    CHECK(!buttons(2000u));
    CHECK(g.reports.size() == 4u && g.reports[0].second == Bytes{1} && g.reports[1].second == Bytes{0});
    CHECK(g.reports[2].second == Bytes{2} && g.reports[3].second == Bytes{0});
    set_up();
    g.regs[kKeypad + 0x24u] = g.regs[kKeypad + 0x18u] = 0u; /* Linux did not start it */
    CHECK(!buttons(1000u) && reg(kKeypad + 0x24u) == 1u && reg(kKeypad + 0x18u) == 0x400u &&
          g.reports.empty());
    set_up();
    g.args.erase("malum_buttons");
    CHECK(buttons(1000u) && !g.published);
    return 0;
}
