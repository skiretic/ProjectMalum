// SPDX-License-Identifier: MIT
/* Host test of the 5 V that the USB-C port gives. The real mt6893_port_power.cpp runs against a model of the MT6360's boost
 * converter, its USB-C controller, and what may be plugged in. The rule is checked at every write and at every moment: 5 V only
 * while there is no other voltage and one device's resistor.
 *
 * Hardware facts: sources in drivers/experimental/mt6893/mt6893_port_power.hpp. */
#include <csetjmp>
#include <cstdio>
#include <cstring>
#include <functional>
#include <random>
#include <string>

#define MALUM_HOST_TEST 1
#include "../drivers/experimental/mt6893/mt6893_port_power.cpp"

static int g_failures = 0;
#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                             \
            ++g_failures;                                                                                    \
        }                                                                                                    \
    } while (0)

namespace pp = malum::mt6893_port_power;
namespace safety = malum::mt6893_safety;

namespace model {
enum class Plug { None, Device, DeviceTurned, DeviceWithChip, Source, Cable, Debug, Hub };
/* Source: USB-C, a voltage 150 ms after it finds our resistor. Cable: USB-A, always a voltage. DeviceWithChip: also a chip
 * in the cable, on the other pin. Hub: has the resistor of a device, and 30 ms later a voltage of its own. */
Plug g_plug;
uint64_t g_plugged_us, g_now_us, g_on_us, g_wrong_us;
uint8_t g_chip[256], g_port[256];
bool g_dead, g_held, g_no_linux, g_pretends, g_weak, g_deaf, g_chip_stops;
bool g_blind_port, g_blind_charger; /* that chip never reports a voltage */
bool
    g_bare; /* the port controller never says "we are the sink", as on the device after a start without Linux. reset() leaves it */
uint8_t g_power_set, g_power_clear; /* other bits of the port's power state */
uint32_t g_lost_writes;             /* the next ones do not arrive */
uint64_t g_kicked_us;
int32_t g_mv;
uint32_t g_age_ms;                 /* of the battery's reading */
uint32_t g_ons, g_writes, g_wakes; /* g_wakes: before the thread, to the port controller */
std::string g_log, g_args;
void (*g_thread)(void *);
std::function<bool()> g_every;
std::jmp_buf g_out;

bool boost() {
    return (g_chip[0x11] & 1u) != 0u;
}
bool is_device() {
    return g_plug == Plug::Device || g_plug == Plug::DeviceTurned || g_plug == Plug::DeviceWithChip;
}
bool outside() {
    if (g_plug == Plug::Cable) return true;
    if (g_plug == Plug::Hub) return g_now_us - g_plugged_us > 30000u;
    return g_plug == Plug::Source && g_port[0x1A] != 0x05u && g_now_us - g_plugged_us > 150000u;
}
void plug(Plug p) {
    g_plug = p;
    g_plugged_us = g_now_us;
}
void refresh() {
    if (g_chip_stops) g_chip[0x11] = 0u;
    /* The watchdog. Only a write of its own restarts it here: whether a read does, too, is not known. */
    if ((g_chip[0x1D] & 0x80u) != 0u && g_now_us - g_kicked_us > 20000000u) g_chip[0x11] = 0u;
    const bool volts = outside() || (boost() && !g_weak);
    g_chip[0xE0] = volts && !g_blind_charger ? 0x80u : 0u;
    g_port[0x1E] = static_cast<uint8_t>(0x08u | (volts && !g_blind_port ? 4u : 0u) | (outside() ? 1u : 0u));
    g_port[0x1E] = static_cast<uint8_t>((g_port[0x1E] | g_power_set) & ~g_power_clear);
    const bool source = g_port[0x1A] == 0x05u;
    uint32_t one = 0u, two = 0u;
    if (source) {
        if (g_plug == Plug::Device || g_plug == Plug::DeviceWithChip || g_plug == Plug::Debug ||
            g_plug == Plug::Hub)
            one = 2u;
        if (g_plug == Plug::DeviceTurned || g_plug == Plug::Debug) two = 2u;
        if (g_plug == Plug::DeviceWithChip) two = 1u;
    } else if (g_plug == Plug::Source || g_plug == Plug::Cable)
        one = (g_port[0x1A] & 3u) == 2u ? 1u : 0u;
    g_port[0x1D] = static_cast<uint8_t>((source || g_bare ? 0u : 0x10u) | two << 2 | one);
    if (g_port[0x8F] != 0x7Au) g_port[0x1D] = 0u; /* asleep */
    /* Two voltages, or 5 V for nobody: at most until the next look or two. */
    if (boost() && (outside() || !is_device()) &&
        !g_dead) /* nobody can do anything while the chips are silent */
        g_wrong_us = g_wrong_us == 0u ? g_now_us : g_wrong_us;
    else
        g_wrong_us = 0u;
    CHECK(g_wrong_us == 0u || g_now_us - g_wrong_us <= 250000u);
}
void reset(const char *args, bool no_linux = true) {
    std::memset(g_chip, 0, sizeof(g_chip));
    std::memset(g_port, 0, sizeof(g_port));
    g_chip[0x15] = 25u << 2; /* 5.05 V */
    g_chip[0x1A] = 0x5Bu;    /* 2.4 A or so */
    g_chip[0x1D] = 0x52u;
    /* As the bootloader leaves it; or as Linux does after a sink, one pin. */
    g_port[0x1A] = no_linux ? 0x0Au : 0x0Eu;
    g_port[0x1C] = no_linux ? 0x68u : 0x70u;
    g_port[0x8F] = no_linux ? 0x52u : 0x7Au;
    g_port[0x1F] = 0x80u;
    g_plug = Plug::None;
    g_now_us = 5000000u;
    g_plugged_us = g_wrong_us = 0u;
    g_dead = g_held = g_weak = g_deaf = g_chip_stops = g_pretends = g_blind_port = g_blind_charger = false;
    g_power_set = g_power_clear = 0u;
    g_lost_writes = g_age_ms = 0u;
    g_kicked_us = 0u;
    g_no_linux = no_linux;
    g_mv = 3900;
    g_ons = g_writes = g_wakes = 0u;
    g_log.clear();
    g_args = std::string(" ") + args + " ";
    g_thread = nullptr;
    pp::g_started = pp::g_stopping = 0u;
    pp::g_ours = pp::g_asking = 0u;
    pp::g_alive_us = 0u;
}
/* So many ms; `every` before each look, with the time since the start. */
void run(uint32_t ms, std::function<void(uint32_t)> every = {}) {
    const uint64_t from = g_now_us;
    g_every = [=] {
        const auto at = static_cast<uint32_t>((g_now_us - from) / 1000u);
        if (every) every(at);
        refresh();
        return at < ms;
    };
    refresh();
    if (!g_thread) pp::start();
    CHECK(g_thread != nullptr);
    if (g_thread && setjmp(g_out) == 0) g_thread(nullptr);
}
} // namespace model
using namespace model;

namespace malum::mt6893_i2c {
Session::Session(Bus bus, uint32_t, bool) noexcept : bus_(static_cast<uint32_t>(bus)) {
    CHECK(bus == Bus::I2c5 && !g_held);
    held_ = ready_ = g_held = true;
}
Session::~Session() noexcept {
    g_held = false;
}
bool Session::read(uint8_t address, uint8_t reg, uint8_t *data, uint32_t length) noexcept {
    CHECK(length == 1u && (address == 0x34u || address == 0x4Eu));
    refresh();
    if (g_dead) return false;
    *data = address == 0x34u ? g_chip[reg] : g_port[reg];
    empty_.read(address, reg, *data);
    return true;
}
bool Session::write(uint8_t address, const uint8_t *data, uint32_t length) noexcept {
    const bool on = address == 0x34u && empty_.take(data[0], data[1]);
    CHECK(length == 2u && (on || write_allowed(Bus::I2c5, address, data, length)));
    if (g_dead) return false;
    ++(address == 0x4Eu && !g_thread && pp::g_started == 0u ? g_wakes : g_writes);
    if (g_lost_writes != 0u) return --g_lost_writes, true;
    if (address == 0x34u) {
        if (data[0] != 0x11u) {
            CHECK((data[0] == 0x1Au && data[1] == 0x50u) ||
                  (data[0] == 0x1Du && (!boost() || data[1] == 0xD2u)));
            g_chip[data[0]] = data[1];
            if (data[0] == 0x1Du) g_kicked_us = g_now_us;
            return true;
        }
        if (data[1] == 1u) {
            refresh();
            CHECK(g_chip[0x1D] == 0xD2u && g_chip[0x1A] == 0x50u && (g_port[0x1F] & 0x0Cu) == 0u);
            CHECK(!outside() && (g_port[0x1E] & 4u) == 0u && is_device() && !boost() && g_mv >= 3500);
            CHECK(g_port[0x1A] == 0x05u && g_port[0x2F] == 0u && g_port[0x1C] == 0x70u);
            ++g_ons;
            g_on_us = g_now_us;
        }
        if (!g_deaf) g_chip[0x11] = data[1];
    } else {
        /* A source's resistor only on an empty port, and ours only comes back once the 5 V are off. */
        CHECK(!boost());
        if (data[0] == 0x1Au && data[1] == 0x05u) CHECK((g_port[0x1E] & 4u) == 0u);
        if (data[0] == 0x8Fu) CHECK(g_port[0x1C] == 0x70u && !g_thread);
        g_port[data[0]] = data[1];
    }
    refresh();
    return true;
}
} // namespace malum::mt6893_i2c
namespace malum::mt6893_safety {
Reading last_reading() noexcept {
    Reading r = {};
    r.battery_ok = g_mv != 0;
    r.now_ms = static_cast<uint32_t>(g_now_us / 1000u);
    r.at_ms = r.now_ms - g_age_ms;
    r.mv = g_mv;
    return r;
}
bool from_bootloader() noexcept {
    return g_no_linux && !g_pretends;
}
bool without_linux() noexcept {
    return g_no_linux;
}
} // namespace malum::mt6893_safety

namespace malum::mt6893_pd {
bool g_talks; /* mt6893_pd_test.cpp has the real one */
Agreed agreed() noexcept {
    return {};
}
bool enabled() noexcept {
    return false;
}
bool active() noexcept {
    return g_talks;
}
} // namespace malum::mt6893_pd

extern "C" {
void malum_darwin_iolog_tramp(const char *format, const uint64_t *args, size_t count) {
    uint64_t v[16] = {};
    char line[512];
    for (size_t i = 0; i < count && i < 16u; ++i)
        v[i] = args[i];
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wformat-nonliteral"
#pragma clang diagnostic ignored "-Wformat-security"
    std::snprintf(line, sizeof(line), format, v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[8], v[9],
                  v[10], v[11], v[12], v[13], v[14], v[15]);
#pragma clang diagnostic pop
    g_log += line;
}
void kpi_clock_get_uptime(uint64_t *t) {
    *t = g_now_us;
}
void kpi_absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns) {
    *ns = t * 1000u;
}
void kpi_IOSleep(unsigned ms) {
    CHECK(!g_held && ms != 0u);
    for (; ms != 0u; --ms) { /* so that the rule is looked at every ms */
        g_now_us += 1000u;
        if (g_every && !g_every()) std::longjmp(g_out, 1);
    }
}
void *kpi_IOCreateThread(malum::IOThreadFunc fn, void *) {
    g_thread = fn;
    return &g_thread;
}
int kpi_PE_parse_boot_argn(const char *name, void *value, int size) {
    const auto at = g_args.find(" " + std::string(name) + "=");
    if (at == std::string::npos) return 0;
    const int v = std::stoi(g_args.substr(at + std::strlen(name) + 2u));
    std::memcpy(value, &v, static_cast<size_t>(size));
    return 1;
}
}

static bool logged(const char *text) {
    return g_log.find(text) != std::string::npos;
}

/* When it runs at all. */
static void who_decides() {
    for (const auto &[args, no_linux, runs] :
         {std::tuple{"", true, false}, std::tuple{"", false, false},
          std::tuple{"malum_usb_5v=1", false, true}, std::tuple{"malum_usb_5v=1", true, true},
          std::tuple{"malum_usb_5v=0", true, false}, std::tuple{"malum_usb_5v=2", true, false}}) {
        reset(args, no_linux);
        pp::start();
        CHECK((g_thread != nullptr) == runs && g_writes == 0u && pp::quiesce(200u) && g_writes == 0u);
    }
    for (const bool asked : {false, true}) { /* malum_no_linux=1 alone is not enough */
        reset(asked ? "malum_usb_5v=1" : "");
        g_pretends = true;
        pp::start();
        CHECK((g_thread != nullptr) == asked);
    }
    reset("malum_usb_5v=1");
    g_dead = true;
    pp::start();
    CHECK(g_thread == nullptr && logged("does not answer"));
}

/* The port controller, which the bootloader leaves asleep. */
static void waking() {
    for (const char *args : {"", "malum_usb_5v=0"}) {
        reset(args);
        pp::start();
        CHECK(g_wakes == 2u && g_writes == 0u && g_port[0x8F] == 0x7Au && g_port[0x1C] == 0x70u &&
              logged("8f=52 1c=68: now awake"));
        refresh();
        CHECK(g_port[0x1D] == 0x10u);
    }
    for (const uint8_t control : {uint8_t{0x70}, uint8_t{0x71}}) { /* malum_no_linux=1, or no word at all */
        reset("", false);
        g_port[0x1C] = control;
        g_no_linux = g_pretends = control == 0x71u;
        pp::start();
        CHECK(g_wakes == 0u && g_port[0x1C] == control && g_log.empty());
    }
    for (const auto &[mode, control] :
         {std::pair{0x5A, 0x68}, std::pair{0x52, 0x60}, std::pair{0x7A, 0x68}}) {
        reset("malum_usb_5v=1");
        g_port[0x8F] = static_cast<uint8_t>(mode);
        g_port[0x1C] = static_cast<uint8_t>(control);
        run(20000u);
        CHECK(g_wakes == 0u && g_ons == 0u && logged("left as they are") && logged("unknown settings"));
    }
    reset("malum_usb_5v=1"); /* what is written does not arrive */
    plug(Plug::Device);
    g_lost_writes = 1u;
    run(30000u);
    CHECK(g_wakes == 1u && g_ons == 0u && g_port[0x8F] == 0x52u && logged("NOT awake"));
}

static void devices() {
    for (const Plug p : {Plug::Device, Plug::DeviceTurned, Plug::DeviceWithChip}) {
        reset("malum_usb_5v=1");
        plug(p); /* there from the start */
        run(20000u);
        CHECK(boost() && g_ons == 1u && g_on_us > 5000000u + 2000000u && g_on_us < 5000000u + 7000000u &&
              logged("5 V on"));
        CHECK(g_chip[0x1D] == 0xD2u);
        g_lost_writes = 2u; /* tried again */
        CHECK(pp::quiesce(200u) && !boost() && g_port[0x1A] == 0x0Au && logged("5 V off: ok") &&
              g_chip[0x1D] == 0x52u);
        run(20000u); /* the thread ends, or would, without another try */
        CHECK(!boost() && g_ons == 1u);
    }
    /* In and out again and again. */
    reset("malum_usb_5v=1");
    uint32_t looks_on = 0u;
    run(120000u, [&](uint32_t ms) {
        const bool in = ms % 12000u >= 4000u;
        if (in != is_device()) plug(in ? Plug::Device : Plug::None);
        looks_on += boost();
    });
    CHECK(g_ons == 10u && looks_on > 40000u && !logged("given up"));
    /* As Linux leaves the port after a session with a contract. */
    reset("malum_usb_5v=1", false);
    g_port[0x2F] = 0x21u;
    g_port[0x1C] = 0x71u;
    run(20000u, [](uint32_t ms) {
        if (ms == 8000u) plug(Plug::Device);
    });
    CHECK(boost() && g_port[0x2F] == 0u && g_port[0x1C] == 0x70u);
    /* 5 V that Linux has switched on for a device stay Linux's. */
    reset("malum_usb_5v=1", false);
    plug(Plug::Device);
    g_port[0x1A] = 0x04u;
    g_chip[0x11] = 1u;
    run(30000u);
    CHECK(boost() && g_writes == 0u && g_ons == 0u && pp::quiesce(200u) && boost());
}

static void sources() {
    for (const Plug p : {Plug::Source, Plug::Cable, Plug::Hub}) {
        reset("malum_usb_5v=1"); /* there from the start: nothing is written at all */
        plug(p);
        g_port[0x1A] = p == Plug::Source ? 0x0Eu : 0x0Bu;
        run(60000u);
        CHECK(g_ons == 0u && g_writes == 0u);
        for (uint32_t at = 5000u; at < 7300u; at += 7u) { /* at any moment, also while we ask */
            reset("malum_usb_5v=1");
            run(12000u, [&](uint32_t ms) {
                if (ms == at) plug(p);
            });
            CHECK(g_ons == 0u && (g_port[0x1E] & 4u) != 0u && g_port[0x1A] == 0x0Au);
        }
        if (p == Plug::Hub) continue; /* from one device to the next within 200 ms cannot be told */
        for (uint32_t at = 9000u; at < 9300u; at += 7u) { /* right after a device */
            reset("malum_usb_5v=1");
            plug(Plug::Device);
            run(20000u, [&](uint32_t ms) {
                if (ms == at) CHECK(boost());
                if (ms == at) plug(p);
            });
            CHECK(g_ons == 1u && !boost() && (g_port[0x1E] & 4u) != 0u);
        }
    }
    /* The two chips disagree: one of them is enough. The hub looks like a device, so nothing else keeps the 5 V off. */
    for (const bool port : {false, true}) {
        reset("malum_usb_5v=1");
        plug(Plug::Hub);
        g_plugged_us = 0u; /* its voltage is there from the start */
        (port ? g_blind_port : g_blind_charger) = true;
        run(30000u);
        CHECK(g_ons == 0u && g_writes == 0u && logged("the port has a voltage"));
    }
    reset("malum_usb_5v=1");
    plug(Plug::Debug);
    run(20000u);
    CHECK(g_ons == 0u);
}

static void doubts() {
    const std::pair<const char *, std::function<void()>> cases[] = {
        {"the boost is not set to 5 V", [] { g_chip[0x15] = 57u << 2; }},
        {"the boost is not set to 5 V", [] { g_chip[0x15] = 0u; }},
        {"0x11 HAS UNKNOWN BITS", [] { g_chip[0x11] = 4u; }},
        {"0x11 HAS UNKNOWN BITS", [] { g_chip[0x11] = 0x80u; }}, /* as the bootloader left it once */
        {"watchdog is not", [] { g_chip[0x1D] = 0xD2u; }},
        {"watchdog is not", [] { g_chip[0x1D] = 0x42u; }},
        {"does not watch", [] { g_power_clear = 8u; }},
        {"does not watch", [] { g_power_set = 0x10u; }},
        {"does not watch", [] { g_power_set = 0x40u; }},
        {"too much voltage", [] { g_port[0x1F] = 0x84u; }},
        {"too much voltage", [] { g_port[0x1F] = 0x88u; }},
        {"battery is low", [] { g_age_ms = 3100u; }},
        {"unknown settings", [] { g_port[0x1C] = 0x60u; }},
        {"unknown resistors", [] { g_port[0x1A] = 0x4Au; }},
        {"battery is low", [] { g_mv = 3550; }},
        {"battery is low", [] { g_mv = 0; }},
    };
    for (const auto &[text, change] : cases) {
        reset("malum_usb_5v=1");
        plug(Plug::Device);
        change();
        run(30000u);
        CHECK(g_ons == 0u && g_writes == 0u && logged(text));
    }
    /* The battery goes down while a device is there. */
    reset("malum_usb_5v=1");
    plug(Plug::Device);
    run(40000u, [](uint32_t ms) {
        if (ms == 10000u) CHECK(boost());
        if (ms == 10000u) g_mv = 3550;
        if (ms == 15000u) CHECK(boost());
        if (ms == 15000u) g_mv = 3490;
        if (ms == 20000u) g_mv = 3590;
    });
    CHECK(!boost() && g_ons == 1u);
    /* Overloaded: no voltage arrives, the chip switches off, or it does not keep what is written. A few tries. */
    for (const uint32_t what : {0u, 1u, 2u}) {
        reset("malum_usb_5v=1");
        plug(Plug::Device);
        g_weak = what == 0u;
        g_deaf = what == 2u;
        run(200000u, [&](uint32_t) {
            if (what == 1u) g_chip_stops = boost() && g_now_us - g_on_us > 20000u;
        });
        CHECK(!boost() && g_ons == 5u && g_port[0x1A] == 0x0Au && logged("given up"));
    }
    /* A cut-off some time after each start: the count goes on, up to a minute; then there is a limit in all. */
    for (const auto &[after_ms, times] :
         {std::pair{800u, 5u}, std::pair{3000u, 5u}, std::pair{61000u, 10u}}) {
        reset("malum_usb_5v=1");
        plug(Plug::Device);
        run(1200000u,
            [after = after_ms](uint32_t) { g_chip_stops = boost() && g_now_us - g_on_us > after * 1000u; });
        CHECK(!boost() && g_ons == times && logged("given up"));
    }
    /* A device that comes and goes within a second. */
    reset("malum_usb_5v=1");
    run(600000u, [](uint32_t) {
        if (boost() && g_now_us - g_on_us > 900000u)
            plug(Plug::None);
        else if (g_plug == Plug::None && g_now_us - g_plugged_us > 13500000u)
            plug(Plug::Device);
    });
    CHECK(!boost() && g_ons == 10u && logged("gone already") && logged("given up"));
    /* The port reports a fault: off, and it has to be gone before another try. */
    reset("malum_usb_5v=1");
    plug(Plug::Device);
    run(60000u, [](uint32_t ms) {
        if (ms == 10000u) CHECK(boost());
        if (ms == 10000u) g_port[0x1F] |= 8u;
        if (ms == 10300u) CHECK(!boost());
    });
    CHECK(!boost() && g_ons == 1u && logged("at the port") && logged("reports too much"));
    /* The chips fall silent: off as soon as they answer. */
    reset("malum_usb_5v=1");
    plug(Plug::Device);
    run(30000u, [](uint32_t ms) {
        if (ms == 10000u) g_dead = true;
        if (ms == 10500u) plug(Plug::None);
        if (ms == 15000u) g_dead = false;
        if (ms == 15200u) CHECK(!boost());
    });
    CHECK(!boost() && g_ons == 1u && logged("do not answer"));
}

/* Nobody is there any more to switch them off. */
static void nobody_left() {
    const auto pass = [](uint32_t ms) {
        for (; ms != 0u; --ms) {
            g_now_us += 1000u;
            refresh();
        }
    };
    const auto on = [] {
        reset("malum_usb_5v=1");
        plug(Plug::Device);
        run(60000u);
        CHECK(boost());
    };
    on(); /* the charger's watchdog */
    pass(21000u);
    CHECK(!boost());
    on(); /* this driver's thread hangs, the safety layer's does not */
    pp::check_alive(50u);
    pass(2500u);
    pp::check_alive(50u);
    CHECK(boost());
    pass(1000u);
    pp::check_alive(50u);
    CHECK(!boost() && logged("NOBODY LOOKS AFTER") && g_port[0x1A] == 0x0Au);
    const uint32_t writes = g_writes;
    pass(10000u);
    pp::check_alive(50u);
    CHECK(g_writes == writes);
    on(); /* the bus fails at first */
    pass(3500u);
    g_dead = true;
    pp::check_alive(50u);
    pass(1000u);
    g_dead = false;
    pp::check_alive(50u);
    CHECK(boost());
    pass(2100u);
    pp::check_alive(50u);
    CHECK(!boost());
    on(); /* an emergency stop waits for no console */
    g_log.clear();
    CHECK(pp::quiesce(50u, true) && !boost() && g_log.empty());
    /* A stop while the port asks: a charger has to find us afterwards. */
    for (const uint32_t at : {3000u, 20000u}) {
        reset("malum_usb_5v=1");
        uint32_t end = 0u;
        run(at + 3000u, [&](uint32_t ms) {
            if (ms > at && end == 0u && g_port[0x1A] == 0x05u) {
                end = ms;
                CHECK(pp::quiesce(200u) && g_port[0x1A] == 0x0Au);
            }
        });
        CHECK(end != 0u && g_port[0x1A] == 0x0Au);
    }
}

/* Of each chip its own word, new for every try. */
static void both_chips() {
    for (uint32_t what = 0u; what < 64u; ++what) {
        pp::Empty e;
        const bool port = what & 1u, charger = what & 2u;
        if (port) e.read(0x4Eu, 0x1Eu, what & 4u ? 0x0Cu : what & 8u ? 0u : 0x08u);
        if (charger) e.read(0x34u, 0xE0u, what & 16u ? 0x80u : 0x40u);
        if (what & 32u) e.read(0x34u, 0x1Eu, 8u), e.read(0x4Eu, 0xE0u, 0u); /* the other chip's register */
        CHECK(e.take(0x11u, 1u) == (port && charger && !(what & (4u | 8u | 16u))));
        CHECK(!e.take(0x11u, 1u));
    }
    for (const auto &[reg, value] : {std::pair{0x11, 3}, std::pair{0x11, 0x81}, std::pair{0x12, 1}}) {
        pp::Empty e;
        e.read(0x4Eu, 0x1Eu, 8u);
        e.read(0x34u, 0xE0u, 0u);
        CHECK(!e.take(static_cast<uint8_t>(reg), static_cast<uint8_t>(value)));
    }
    const uint8_t on[2] = {0x11u, 1u};
    CHECK(!malum::mt6893_i2c::write_allowed(malum::mt6893_i2c::Bus::I2c5, 0x34u, on, 2u));
}

/* Anything but the hub in any order. The model checks the rule every ms. */
static void anything() {
    for (uint32_t seed = 1u; seed <= 60u; ++seed) {
        std::mt19937 random(seed);
        reset("malum_usb_5v=1");
        uint32_t next = 0u;
        run(120000u, [&](uint32_t ms) {
            if (ms < next) return;
            plug(static_cast<Plug>(random() % 7u));
            next = ms + 1u + random() % (random() % 4u == 0u ? 6000u : 400u);
        });
        CHECK(pp::quiesce(200u) && !boost());
    }
}

int main() {
    who_decides();
    waking();
    both_chips();
    for (const bool bare : {false, true}) {
        g_bare = bare;
        devices();
        sources();
        doubts();
        nobody_left();
        anything();
    }
    if (g_failures == 0) std::puts("mt6893_port_power_test: ok");
    return g_failures != 0;
}
