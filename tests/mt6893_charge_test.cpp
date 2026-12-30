// SPDX-License-Identifier: MIT
/* Host test of the charger driver. The real mt6893_charge.cpp runs against a model of the MT6360's charger, its USB-C
 * controller, a supply and the battery. Every write is checked where it arrives: never while the boost is on, never above
 * what the supply offers, 1.5 A or 2.5 A with malum_charge=3, nothing but the three registers.
 *
 * Hardware facts: sources in drivers/experimental/mt6893/mt6893_charge_policy.hpp and mt6893_port_power.hpp. */
#include <csetjmp>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <string>

#define MALUM_HOST_TEST 1
#include "../drivers/experimental/mt6893/mt6893_charge.cpp"

static int g_failures = 0;
#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                             \
            ++g_failures;                                                                                    \
        }                                                                                                    \
    } while (0)

namespace chg = malum::mt6893_charge;
namespace safety = malum::mt6893_safety;

namespace model {
uint8_t g_chip[256], g_port[256];
bool g_chip_hot; /* by its own sensor */
bool g_ports;    /* the port has resistors and plugs, not only a voltage */
uint32_t g_pin;  /* 1 or 2: where the plug has its source's pin */
uint32_t g_port_writes;
std::function<void()> g_after_port_write;
bool g_lost; /* the charger does not get the voltage that is there */
bool g_plugged, g_dead, g_deaf, g_boost, g_held;
bool g_deaf_input;                 /* only the input's limit is not kept */
int32_t g_offer, g_really;         /* mA: by the resistor, and before the voltage falls */
int32_t g_contract;                /* 0: none */
int32_t g_least_seen, g_most_seen; /* of the input limit */
int32_t g_need = 3000;             /* what device and battery would take */
int32_t g_cable;                   /* mOhm from a supply of 5.1 V to the charger; 0: g_really counts */
uint32_t g_writes;
safety::Reading g_reading;
bool g_fresh;
bool g_alone; /* the second charger is off */
bool g_bare;  /* no Linux before: the port has fixed resistors and never says who the sink is */
uint64_t g_now_us;
std::string g_log, g_args;
void (*g_thread)(void *);
std::function<bool()> g_every;
std::jmp_buf g_out;
struct Battery {
    bool external, charging, installed, registered;
    uint32_t percent, mv, updates, supply_changes, charging_changes;
    int32_t ma, minutes;
} g_battery;

int32_t limit() {
    return chg::input_ma(g_chip[0x13]);
}
int32_t current() {
    return chg::current_ma(g_chip[0x17]);
}
/* What keeps the voltage at the floor. */
int32_t held() {
    return g_cable != 0 ? (5100 - chg::floor_mv(g_chip[0x16])) * 1000 / g_cable : g_really;
}
int32_t most_input() {
    return g_args.find(" malum_charge=3 ") == std::string::npos ? 1500
           : g_offer >= 3000 || g_contract > 1500               ? 2500
                                                                : 1500;
}
void refresh_port() {
    const bool there = g_plugged || g_boost;
    g_chip[0x11] = g_boost ? 1u : 0u;
    const bool sags = g_plugged && !g_boost && (g_need < limit() ? g_need : limit()) > held();
    g_chip[0xE0] = static_cast<uint8_t>((there && !g_lost ? 0x80u : 0u) | (sags ? 0x40u : 0u) |
                                        (g_chip_hot ? 0x10u : 0u));
    g_port[0x1E] = static_cast<uint8_t>((there ? 0x0Cu : 0u) | (g_plugged && !g_boost ? 1u : 0u));
    const uint32_t rp = g_offer >= 3000 ? 3u : g_offer >= 1500 ? 2u : g_offer > 0 ? 1u : 0u;
    g_port[0x1D] = g_boost ? 0x02u : static_cast<uint8_t>(0x10u | (g_plugged ? rp : 0u));
    if (!g_ports || g_boost) return;
    /* No voltage without our resistor on that pin, and none on a pin that has 5 V for the cable. */
    const uint32_t shift = g_pin == 2u ? 2u : 0u;
    const bool found = g_plugged && (g_port[0x1A] >> shift & 3u) == 2u;
    if (found) return void(g_port[0x1D] = static_cast<uint8_t>(0x10u | rp << shift));
    g_port[0x1D] = 0x10u;
    g_port[0x1E] = static_cast<uint8_t>(0x09u | (g_port[0x1C] & 1u) << 1);
    g_chip[0xE0] = 0u;
}
void refresh() {
    refresh_port();
    if (!g_bare) return;
    g_port[0x1D] &= 0x0Fu;
    g_port[0x1E] &= 0xFEu;
}
/* As the bootloader leaves it, or Linux. */
void reset(const char *args, bool linux_first = false) {
    std::memset(g_chip, 0, sizeof(g_chip));
    std::memset(g_port, 0, sizeof(g_port));
    g_chip[0x12] = 0x1Bu;
    g_chip[0x13] = linux_first ? 0x72u : 0x22u;
    g_chip[0x14] = 0x5Au;
    g_chip[0x16] = linux_first ? 0x0Bu : 0x0Du;
    g_chip[0x17] = linux_first ? 0x38u : 0x10u;
    g_chip[0x1D] = 0x52u;
    g_port[0x2F] = linux_first ? 0x21u : 0u;
    g_plugged = g_fresh = g_alone = true;
    g_dead = g_deaf = g_boost = g_held = g_chip_hot = g_lost = g_ports = g_deaf_input = false;
    g_bare = false;
    g_pin = 1u;
    g_port_writes = 0u;
    g_after_port_write = nullptr;
    g_port[0x1A] = 0x0Eu;
    g_port[0x1C] = linux_first ? 0x71u : 0x70u;
    g_offer = g_really = 3000;
    g_contract = linux_first ? 1500 : 0;
    g_need = 3000;
    g_cable = 0;
    g_writes = 0u;
    g_now_us = 5000000u;
    g_log.clear();
    g_args = std::string(" ") + args + " ";
    g_thread = nullptr;
    g_every = nullptr;
    g_battery = {};
    g_battery.percent = 999u;
    g_reading = {};
    g_reading.protects = g_reading.soc_ok = g_reading.board_ok = g_reading.battery_ok = true;
    g_reading.soc_mc = 50000;
    g_reading.board_mc = 38000;
    g_reading.mv = 3900;
    g_reading.ma = -300;
    chg::g = {};
    refresh();
}
void started() {
    g_thread = nullptr;
    chg::start();
    CHECK(g_thread != nullptr);
}
/* Seconds from now; `every` before each look. */
void go(uint32_t seconds, std::function<void(uint32_t)> every = {}) {
    const uint64_t from = g_now_us;
    uint32_t looks = 0u, last = ~0u;
    g_least_seen = 99999;
    g_most_seen = 0;
    g_every = [=]() mutable {
        const auto at = static_cast<uint32_t>((g_now_us - from) / 1000000u);
        if (at >= seconds) return false;
        if (at != last) {
            last = at;
            if (every) every(looks++);
        }
        refresh();
        if (limit() < g_least_seen) g_least_seen = limit();
        if (limit() > g_most_seen) g_most_seen = limit();
        return true;
    };
}
/* Runs the thread from its beginning until all the seconds of go() are over. */
void run() {
    if (setjmp(g_out) == 0) g_thread(nullptr);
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
    CHECK(bus_ == static_cast<uint32_t>(Bus::I2c5) && length == 1u && (address == 0x34u || address == 0x4Eu));
    refresh();
    if (g_dead) return false;
    *data = address == 0x34u ? g_chip[reg] : g_port[reg];
    return true;
}
bool Session::write(uint8_t address, const uint8_t *data, uint32_t length) noexcept {
    CHECK(write_allowed(Bus::I2c5, address, data, length));
    if (address == 0x4Eu) {
        refresh();
        CHECK(length == 2u && g_ports && !g_boost &&
              (g_port[0x1E] & 0x14u) == 0u); /* nothing there, nothing given */
        if (data[0] == 0x1Au) CHECK((g_port[0x1C] & 1u) == 0u && g_port[0x2F] == 0u && limit() == 500);
        if (g_dead) return false;
        ++g_port_writes;
        if (!g_deaf) g_port[data[0]] = data[1];
        if (g_after_port_write) g_after_port_write();
        return true;
    }
    CHECK(address == 0x34u && length == 2u && (data[0] == 0x13u || data[0] == 0x16u || data[0] == 0x17u) &&
          !g_boost);
    if (g_dead) return false;
    ++g_writes;
    if (data[0] == 0x16u) {
        CHECK(data[1] == 0x0Bu && g_args.find(" malum_charge=1 ") == std::string::npos);
    } else if (data[0] == 0x13u) {
        const int32_t to = chg::input_ma(data[1]);
        CHECK(to >= 500 && to <= most_input() && !chg::by_contract(g_chip[0x16]));
        const int32_t offer = g_ports && g_offer > 1500 ? 1500 : g_offer;
        const int32_t most = g_contract != 0 ? g_contract : offer;
        CHECK(!g_plugged || to <= (most < 500 ? 500 : most) || to < limit());
        CHECK((data[1] & 3u) == 2u); /* the other bits stay */
    } else
        CHECK(chg::current_ma(data[1]) <= 1500 && (data[1] & 3u) == 0u);
    if (!g_deaf && !(g_deaf_input && data[0] == 0x13u)) g_chip[data[0]] = data[1];
    return true;
}
} // namespace malum::mt6893_i2c
namespace malum::mt6893_safety {
bool from_bootloader() noexcept {
    return g_bare;
}
bool second_charger_off() noexcept {
    return g_alone;
}
Reading last_reading() noexcept {
    Reading r = g_reading;
    r.now_ms = static_cast<uint32_t>(g_now_us / 1000u);
    r.at_ms = g_fresh ? r.now_ms - 100u : 1u;
    return r;
}
} // namespace malum::mt6893_safety

namespace malum::mt6893_awake {
bool hold() noexcept {
    return g_args.find(" sleepy ") == std::string::npos;
}
} // namespace malum::mt6893_awake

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
static int g_object;
malum::IOService *kpi_IOPMPowerSource_powerSource() {
    return reinterpret_cast<malum::IOService *>(&g_object);
}
void kpi_IOPMPowerSource_setExternalConnected(malum::IOService *, bool v) {
    g_battery.supply_changes += v != g_battery.external;
    g_battery.external = v;
}
void kpi_IOPMPowerSource_setExternalChargeCapable(malum::IOService *, bool) {}
void kpi_IOPMPowerSource_setBatteryInstalled(malum::IOService *, bool v) {
    g_battery.installed = v;
}
void kpi_IOPMPowerSource_setIsCharging(malum::IOService *, bool v) {
    g_battery.charging_changes += v != g_battery.charging;
    g_battery.charging = v;
}
void kpi_IOPMPowerSource_setCurrentCapacity(malum::IOService *, uint32_t v) {
    g_battery.percent = v;
}
void kpi_IOPMPowerSource_setMaxCapacity(malum::IOService *, uint32_t v) {
    CHECK(v == 100u);
}
void kpi_IOPMPowerSource_setTimeRemaining(malum::IOService *, int32_t v) {
    g_battery.minutes = v;
}
void kpi_IOPMPowerSource_setAmperage(malum::IOService *, int32_t v) {
    g_battery.ma = v;
}
void kpi_IOPMPowerSource_setVoltage(malum::IOService *, uint32_t v) {
    g_battery.mv = v;
}
void kpi_IOPMPowerSource_updateStatus(malum::IOService *) {
    CHECK(g_battery.registered && !g_held);
    ++g_battery.updates;
}
malum::IOService *kpi_IOService_getResourceService() {
    return reinterpret_cast<malum::IOService *>(&g_object);
}
bool kpi_IOService_attach(malum::IOService *, malum::IOService *) {
    return true;
}
bool kpi_IOService_start(malum::IOService *, malum::IOService *) {
    return true;
}
void kpi_IOService_registerService(malum::IOService *, malum::IOOptionBits) {
    CHECK(g_battery.percent <= 100u); /* nobody finds it before it knows something */
    g_battery.registered = true;
}
void malum_darwin_iolog_tramp(const char *format, const uint64_t *args, size_t count) {
    uint64_t v[32] = {};
    char line[1024];
    for (size_t i = 0; i < count && i < 32u; ++i)
        v[i] = args[i];
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wformat-nonliteral"
#pragma clang diagnostic ignored "-Wformat-security"
    std::snprintf(line, sizeof(line), format, v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[8], v[9],
                  v[10], v[11], v[12], v[13], v[14], v[15], v[16], v[17], v[18], v[19], v[20], v[21], v[22],
                  v[23], v[24], v[25]);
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
    CHECK(!g_held);
    g_now_us += ms * 1000u;
    if (g_every && !g_every()) std::longjmp(g_out, 1);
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

static void what_may_be_written() {
    using malum::mt6893_i2c::Bus;
    uint32_t allowed = 0u;
    for (uint32_t chip = 0; chip < 128u; ++chip)
        for (uint32_t reg = 0; reg < 256u; ++reg)
            for (uint32_t value = 0; value < 256u; ++value) {
                const uint8_t data[2] = {static_cast<uint8_t>(reg), static_cast<uint8_t>(value)};
                if (!malum::mt6893_i2c::write_allowed(Bus::I2c5, static_cast<uint8_t>(chip), data, 2u))
                    continue;
                /* mt6893_pd_test.cpp has these */
                if ((chip == 0x34u && malum::mt6893_pd::charger_write_allowed(data[0], data[1])) ||
                    (chip == 0x4Eu && malum::mt6893_pd::port_write_allowed(data, 2u) && reg != 0x2Fu &&
                     (reg != 0x1Au || value == 0x0Fu)))
                    continue;
                if (chip == 0x4Eu && reg == 0x2Fu && value == 0x21u) continue;
                ++allowed;
                if (chip == 0x34u && reg == 0x16u) {
                    CHECK(value == 0x0Bu || value == 0x4Fu); /* 4.4 V, and 7.8 for a supply of 9 V */
                    continue;
                }
                if (chip == 0x34u && reg != 0x13u &&
                    reg != 0x17u) { /* the port's 5 V, for mt6893_port_power.cpp */
                    CHECK((reg == 0x11u && value == 0u) || (reg == 0x1Au && (value & 15u) == 0u) ||
                          (reg == 0x1Du && (value == 0x52u || value == 0xD2u)));
                    CHECK(!chg::write_allowed(data[0], data[1]));
                    continue;
                }
                if (chip == 0x4Eu) {
                    CHECK((reg == 0x2Fu && value == 0u) || (reg == 0x1Cu && value == 0x70u) ||
                          (reg == 0x8Fu && value == 0x7Au) ||
                          (reg == 0x1Au && (value == 0x0Au || value == 0x05u)));
                    continue;
                }
                CHECK(chip == 0x34u && (reg == 0x13u || reg == 0x17u));
                CHECK(reg != 0x13u || (value >= 0x20u && value <= 0xC3u && (value & 1u) == 0u));
                CHECK(reg != 0x17u || (value >= 0x10u && value <= 0x3Bu));
            }
    CHECK(allowed == 41u * 2u + 2u + 11u * 4u + 1u + 16u + 2u + 5u);
    const uint8_t two[3] = {0x13u, 0x22u, 0u};
    CHECK(!malum::mt6893_i2c::write_allowed(Bus::I2c5, 0x34u, two, 3u));
    /* The second charger: off, and its watchdog off. */
    for (uint32_t chip = 0; chip < 128u; ++chip)
        for (uint32_t reg = 0; reg < 256u; ++reg)
            for (uint32_t value = 0; value < 256u; ++value) {
                const uint8_t data[3] = {static_cast<uint8_t>(reg), static_cast<uint8_t>(value), 0u};
                const auto c = static_cast<uint8_t>(chip);
                const bool off = chip == 0x1Au && ((reg == 1u && (value & 0x7Eu) == 0x0Au) ||
                                                   (reg == 5u && (value == 0x87u || value == 0x8Fu)));
                CHECK(malum::mt6893_i2c::write_allowed(Bus::I2c3, c, data, 2u) == off);
                CHECK(!malum::mt6893_i2c::write_allowed(Bus::I2c3, c, data, 3u));
                /* The touchscreen: its registers' numbers, and the information mode on and off. */
                const uint32_t both = reg << 8 | value;
                const bool touch = chip == 0x1Au && (both == 0xD000u || both == 0xD007u || both == 0xD101u ||
                                                     both == 0xD109u || both == 0xD1FCu || both == 0xD208u);
                CHECK(malum::mt6893_i2c::write_allowed(Bus::I2c0, c, data, 2u) == touch);
            }
    CHECK(chg::input_ma(0xC2u) == 2500 && chg::input_ma(0x22u) == 500 && chg::input_ma(0x72u) == 1500);
    CHECK(chg::current_ma(0x38u) == 1500 && chg::voltage_mv(0x5Au) == 4350 && chg::floor_mv(0x0Bu) == 4400);
}

/* Without Linux the port controller has only been woken: pins 02 and power 0C with the hub's charger, as on the device. */
static void bare_port() {
    for (const int32_t offer : {500, 1500, 3000}) {
        reset("malum_charge=1 malum_port=1 malum_battery=1");
        g_bare = g_ports = true;
        g_port[0x1A] = 0x0Au;
        g_offer = g_really = offer;
        g_plugged = offer != 3000; /* there from the start, or plugged in later */
        g_reading.ma = 300;
        started();
        go(60u, [](uint32_t s) { g_plugged = g_plugged || s == 20u; });
        run();
        CHECK(limit() == (offer < 1500 ? 500 : 1500) && current() == 500 && logged("we are the sink"));
        CHECK(g_battery.external && g_battery.charging);
        go(20u, [](uint32_t) { g_plugged = false; });
        run();
        CHECK(!g_battery.external && !g_battery.charging && limit() == 500 && g_port_writes == 0u);
    }
    /* Somebody gives power, or the resistors are not a sink's: never. */
    chg::Look l;
    l.pins = 0x02u;
    l.power = 0x1Cu;
    chg::as_sink(l, 0x0Au);
    CHECK(l.pins == 0x02u && l.power == 0x1Cu);
    l.power = 0x0Cu;
    chg::as_sink(l, 0x05u);
    CHECK(l.pins == 0x02u && l.power == 0x0Cu);
    chg::as_sink(l, 0x0Au);
    CHECK(l.pins == 0x12u && l.power == 0x0Du && chg::offered_ma(l.pins) == 1500);
}

static void supplies() {
    /* Without the boot-arg: nothing at all. */
    reset("");
    chg::start();
    CHECK(!g_thread && g_log.empty() && chg::quiesce(200u) && g_writes == 0u);
    /* 1: only looks. */
    reset("malum_charge=1");
    started();
    go(120u);
    run();
    CHECK(g_writes == 0u && limit() == 500 && logged("only reading") && !g_battery.installed &&
          g_battery.updates == 0u);
    CHECK(chg::quiesce(200u) && g_writes == 0u);

    /* From the bootloader, a 3 A supply: up in steps, and the battery's current stays. */
    reset("malum_charge=2");
    started();
    go(5u);
    run();
    CHECK(limit() > 500 && limit() < 1500);
    reset("malum_charge=2");
    started();
    go(60u);
    run();
    CHECK(limit() == 1500 && current() == 500 && logged("all that is offered"));
    CHECK(chg::quiesce(200u) && limit() == 500 && current() == 500 && logged("back at 500 mA: ok"));
    /* 3: the battery may take more, but only once the input can carry it. */
    reset("malum_charge=3");
    started();
    go(60u, [](uint32_t) { CHECK(current() == 500 || limit() >= 1500); });
    run();
    CHECK(limit() == 2500 && current() == 1500);
    /* Not while the second charger may be on: 500 mA, also if Linux left more. */
    for (const bool linux_first : {false, true}) {
        reset("malum_charge=3", linux_first);
        g_alone = false;
        started();
        go(120u, [](uint32_t look) {
            if (look > 1u && look < 60u) CHECK(current() == 500);
            if (look == 60u) g_alone = true;
            if (look == 90u) CHECK(current() == 1500);
            if (look == 90u) g_alone = false;
        });
        run();
        CHECK(limit() == (linux_first ? 1500 : 2500) && current() == 500);
    }
    /* Less on offer, or nothing said. */
    for (const auto &[offer, most] : {std::pair{1500, 1500}, std::pair{500, 500}, std::pair{0, 500}}) {
        reset("malum_charge=2");
        g_offer = g_really = offer;
        started();
        go(90u);
        run();
        CHECK(limit() == most && g_most_seen == most);
    }
    /* The bootloader found a charging port with 1.5 A by the data lines: kept, not raised. */
    reset("malum_charge=2");
    g_chip[0x13] = 0x72u;
    g_offer = 500;
    started();
    go(90u);
    run();
    CHECK(limit() == 1500 && g_writes == 1u);

    /* That was the old supply's. The next one says nothing. */
    reset("malum_charge=2");
    g_chip[0x13] = 0x72u;
    g_offer = 500;
    started();
    go(90u, [](uint32_t look) {
        if (look == 20u) g_plugged = false;
        if (look == 25u) g_plugged = true, g_offer = 0;
    });
    run();
    CHECK(limit() == 500);
    /* It says 3 A and holds less, by its cable or by itself: found within a minute, then nothing swings. One small step every ten
     * minutes, and back at once. */
    for (const int32_t cable : {0, 460, 700})
        for (const char *args : {"malum_charge=2", "malum_charge=3 malum_port=1"}) {
            reset(args);
            g_cable = cable;
            g_really = 1200;
            started();
            uint32_t above = 0u;
            go(3000u, [&](uint32_t look) {
                if (look < 60u) return;
                CHECK(limit() <= held() + 100 && (limit() > held() - 100 || limit() == most_input()));
                above += limit() > held();
            });
            run();
            CHECK(chg::floor_mv(g_chip[0x16]) == 4400 && logged("can hold") == (held() < most_input()) &&
                  above <= 24u);
        }
    /* Not even the least: that much every supply has to give. */
    reset("malum_charge=3");
    g_really = 300;
    started();
    go(300u);
    run();
    CHECK(limit() == 500);
    /* Lost once at 2.5 A: 2 A from then on, and one step more every ten minutes. */
    reset("malum_charge=3");
    started();
    go(2000u, [](uint32_t look) {
        g_lost = look == 60u;
        if (look == 59u) CHECK(limit() == 2500);
        if (look > 62u && look < 600u) CHECK(limit() <= 2000);
        if (look == 700u) CHECK(limit() == 2250);
    });
    run();
    CHECK(limit() == 2500);

    /* Pulled and plugged in again, now with less behind it. */
    reset("malum_charge=2");
    started();
    go(120u, [](uint32_t look) {
        if (look == 40u) g_plugged = false;
        if (look > 42u && look < 50u) CHECK(limit() == 500);
        if (look == 50u) g_plugged = true, g_offer = g_really = 1500;
        if (look > 50u && look < 59u) CHECK(limit() == 500); /* first see whether it stays */
    });
    run();
    CHECK(limit() == 1500 && logged("no supply") && logged("a new supply"));
    /* It lowers its offer while plugged in. */
    reset("malum_charge=2");
    started();
    go(120u, [](uint32_t look) {
        if (look == 40u) g_offer = g_really = 1500;
        if (look > 42u) CHECK(limit() <= 1500);
    });
    run();
    CHECK(limit() == 1500);
}

static void after_linux() {
    /* 2.5 A, which nobody sets today: down to 1.5 A at once. */
    reset("malum_charge=2", true);
    g_contract = 2500;
    g_chip[0x13] = 0xC2u;
    started();
    go(300u);
    run();
    CHECK(limit() == 1500 && current() == 1500 && g_writes == 1u);
    /* With 3 that is what our Linux takes: kept, with nothing written. */
    reset("malum_charge=3", true);
    g_contract = 2500;
    g_chip[0x13] = 0xC2u;
    started();
    go(300u);
    run();
    CHECK(limit() == 2500 && current() == 1500 && g_writes == 0u);
    /* 1.5 A of it: kept, with nothing written. */
    reset("malum_charge=2", true);
    g_contract = 1500;
    g_chip[0x13] = 0x72u;
    started();
    go(300u);
    run();
    CHECK(limit() == 1500 && current() == 1500 && g_writes == 0u);
    /* The contract was for 1 A, and the resistor says 3 A: that only means that we might talk. */
    reset("malum_charge=3", true);
    g_contract = g_really = 1000;
    g_chip[0x13] = 0x4Au;
    started();
    go(120u);
    run();
    CHECK(limit() == 1000 && g_most_seen == 1000);
    /* The same if the settings could not be understood at first. */
    reset("malum_charge=2", true);
    g_contract = 1000;
    g_chip[0x13] = 0x4Au;
    g_chip[0x16] = 0x4Eu; /* 7.8 V: a 9 V contract */
    started();
    go(120u, [](uint32_t look) {
        if (look < 30u) CHECK(g_writes == 0u);
        if (look == 30u) g_chip[0x16] = 0x0Bu;
    });
    run();
    CHECK(limit() == 1000 && logged("a contract for more than 5 V"));
    /* It is not when only the charger loses the voltage. And then not so much again. */
    reset("malum_charge=2", true);
    g_contract = 1500;
    g_chip[0x13] = 0x72u;
    started();
    go(200u, [](uint32_t look) {
        g_lost = look >= 20u && look < 23u;
        if (look > 21u && look < 30u) CHECK(limit() == 500);
        if (look > 23u) CHECK(limit() <= 1000);
    });
    run();
    CHECK(limit() == 1000 && logged("loses the supply"));
    /* A contract is gone when the supply has been away. */
    reset("malum_charge=2", true);
    g_contract = 1000;
    g_chip[0x13] = 0x4Au;
    started();
    go(120u, [](uint32_t look) {
        if (look == 20u) g_plugged = false, g_contract = 0;
        if (look == 25u) g_plugged = true;
    });
    run();
    CHECK(limit() == 1500 && current() == 1500); /* what the battery may take is not the supply's */
}

#include "mt6893_charge_heat.hpp"

static void trouble() {
    /* The port feeds the hub: no write, also not at the end. */
    reset("malum_charge=3 malum_battery=1");
    g_plugged = false;
    g_boost = true;
    started();
    go(120u);
    run();
    CHECK(g_writes == 0u && logged("the port gives power") && !g_battery.external);
    CHECK(chg::quiesce(200u) && g_writes == 0u);
    /* It begins later. The model's CHECK catches a write. */
    reset("malum_charge=3 malum_battery=1");
    started();
    go(120u, [](uint32_t look) {
        if (look == 40u) g_boost = true;
    });
    run();
    CHECK(g_battery.updates > 5u && !g_battery.external);
    g_writes = 0u;
    CHECK(chg::quiesce(200u) && g_writes == 0u);

    /* Heat, from each side: down at once, and back only when it is cool. */
    for (const int which : {0, 1, 2}) {
        reset("malum_charge=3");
        started();
        go(200u, [which](uint32_t look) {
            const bool hot = look >= 50u && look < 100u;
            if (which == 0)
                g_reading.board_mc = hot ? 57000 : look < 120u ? 56000 - (look < 50u ? 10000 : 0) : 44000;
            if (which == 1) g_reading.soc_mc = hot ? 96000 : 60000;
            if (which == 2) g_chip_hot = hot;
            if (look > 56u && look < 100u) CHECK(limit() == 500 && current() == 500);
            if (which == 0 && look > 100u && look < 120u) CHECK(limit() == 500);
        });
        run();
        CHECK(limit() == 2500 && logged("too hot"));
    }
    /* Hot once, and then a load that keeps the board at 53 C: the supply is used again, the battery still gets little. */
    reset("malum_charge=3");
    started();
    go(200u, [](uint32_t look) { g_reading.board_mc = look < 50u ? 40000 : look < 60u ? 57000 : 53000; });
    run();
    CHECK(limit() == 2500 && current() == 500);
    /* malum_charge=1 with Linux's supply: nothing is written but against heat, and all comes back. */
    reset("malum_charge=1", true);
    g_contract = 1500;
    g_chip[0x13] = 0x72u;
    const int32_t input = limit(), battery = current();
    CHECK(input > 500 && battery > 500);
    started();
    go(400u, [=](uint32_t look) {
        g_reading.board_mc = look < 50u    ? 44000
                             : look < 100u ? 46000
                             : look < 150u ? 41000
                             : look < 200u ? 57000
                                           : 41000;
        if (look < 50u) CHECK(g_writes == 0u);
        if (look > 52u && look < 100u) CHECK(limit() == input && current() == 500);
        if (look > 102u && look < 150u) CHECK(limit() == input && current() == battery);
        if (look > 152u && look < 200u) CHECK(limit() == 500 && current() == 500);
    });
    run();
    CHECK(limit() == input && current() == battery && logged("too hot") &&
          logged("the board is warm: 46000") && logged("the board is no longer warm: 41000"));
    /* A loose plug lowers the policy's own ceiling. That is no reason to come back with less. */
    reset("malum_charge=1", true);
    g_contract = 1500;
    g_chip[0x13] = 0x72u;
    started();
    go(200u, [](uint32_t look) {
        g_lost = look == 10u || look == 20u || look == 30u;
        g_reading.board_mc = look >= 60u && look < 80u ? 57000 : 40000;
        if (look > 62u && look < 80u) CHECK(limit() == 500 && current() == 500);
    });
    run();
    CHECK(limit() == 1500 && current() == battery);
    /* The chip: not for one reading, and 86 C is no reason to go on. */
    reset("malum_charge=1", true);
    g_contract = 1500;
    g_chip[0x13] = 0x72u;
    started();
    go(200u, [](uint32_t look) {
        g_reading.soc_mc = look == 20u || look == 30u || (look >= 50u && look < 80u) ? 96000 : 86000;
        if (look < 50u) CHECK(g_writes == 0u);
        if (look > 57u && look < 80u) CHECK(limit() == 500 && current() == 500);
        if (look > 90u) CHECK(limit() == 1500 && current() == 1500);
    });
    run();
    /* No contract, only a resistor that offers 3 A: back to what was there, not to the offer. With the port ours too. */
    for (const char *args : {"malum_charge=1", "malum_charge=1 malum_port=1"}) {
        reset(args);
        started();
        go(200u, [](uint32_t look) {
            g_reading.board_mc = look >= 20u && look < 40u ? 58000 : 40000;
            CHECK(limit() == 500 && current() == 500);
        });
        run();
        CHECK(g_writes == 0u);
        reset(args);
        g_chip[0x13] = 0x4Au; /* 1000 mA */
        started();
        go(200u, [](uint32_t look) { g_reading.board_mc = look >= 20u && look < 40u ? 58000 : 40000; });
        run();
        CHECK(limit() == 1000 && g_writes == 2u);
    }
    unplugged_while_hot();
    /* No temperatures: after 5 s as if it were hot, and back with them. */
    reset("malum_charge=1", true);
    g_contract = 1500;
    g_chip[0x13] = 0x72u;
    started();
    go(300u, [](uint32_t look) {
        g_fresh = look < 20u || look >= 200u;
        if (look < 23u) CHECK(limit() == 1500 && current() == 1500);
        if (look > 28u && look < 200u) CHECK(limit() == 500 && current() == 500);
    });
    run();
    CHECK(limit() == 1500 && current() == 1500);
    /* Limits that are lower than ours stay, and come from nobody else's writes. */
    for (const char *args : {"malum_charge=1", "malum_charge=2"}) {
        reset(args, true);
        g_contract = 1500;
        g_chip[0x13] = 0x72u;
        g_chip[0x17] = 0x08u; /* 300 mA */
        started();
        go(200u, [](uint32_t look) {
            g_reading.board_mc = look < 20u ? 40000 : look < 60u ? 58000 : 40000;
            CHECK(current() == 300);
        });
        run();
        CHECK(limit() == 1500);
    }
    reset("malum_charge=1", true);
    g_chip[0x13] = 0x22u - 0x10u; /* 300 mA */
    started();
    go(100u, [](uint32_t look) { g_reading.board_mc = look < 20u ? 40000 : look < 60u ? 58000 : 40000; });
    run();
    CHECK(limit() == 300 && current() == 1500);
    /* It does not keep what is written: tried three times, then left alone. */
    reset("malum_charge=1", true);
    g_deaf = true;
    g_reading.board_mc = 46000;
    started();
    go(60u);
    run();
    CHECK(g_writes == 3u && logged("only reading from now on"));
    /* For 4 s: a minute later the heat counts again. */
    reset("malum_charge=1", true);
    g_contract = 1500;
    g_chip[0x13] = 0x72u;
    started();
    go(200u, [](uint32_t look) {
        g_deaf = look >= 20u && look < 24u;
        g_reading.board_mc = look < 20u ? 40000 : look < 150u ? 60000 : 40000;
        if (look > 90u && look < 150u) CHECK(limit() == 500 && current() == 500);
    });
    run();
    CHECK(limit() == 1500 && current() == 1500 && logged("only reading from now on") &&
          logged("written again"));
    /* For good: one try a minute, not more. */
    reset("malum_charge=1", true);
    g_deaf = true;
    g_reading.board_mc = 60000;
    started();
    go(330u);
    run();
    CHECK(g_writes == 2u * (3u + 5u)); /* the battery's limit does not wait for the input's */
    /* A warm board, as under full load in Linux: the input stays, the battery gets less. */
    reset("malum_charge=3");
    g_reading.board_mc = 40000;
    started();
    go(120u, [](uint32_t look) {
        if (look == 60u) g_reading.board_mc = 52000;
    });
    run();
    CHECK(limit() == 2500 && current() == 500);

    /* Temperatures that are missing: a moment is nothing, longer is. */
    reset("malum_charge=2", true);
    g_fresh = false;
    started();
    go(4u);
    run();
    CHECK(g_writes == 0u);
    reset("malum_charge=2", true);
    started();
    go(60u, [](uint32_t look) {
        if (look == 20u) g_fresh = false;
    });
    run();
    CHECK(limit() == 500);
    /* The charger is silent for 20 s: back down as soon as it hears something, then up again. */
    reset("malum_charge=2");
    started();
    go(90u, [](uint32_t look) { g_dead = look >= 40u && look < 60u; });
    run();
    CHECK(limit() == 1500 && logged("does not answer") && logged("answers again"));
    reset("malum_charge=2");
    started();
    go(64u, [](uint32_t look) { g_dead = look >= 40u && look < 60u; });
    run();
    CHECK(limit() == 500);
    /* It takes nothing: given up. */
    reset("malum_charge=2");
    g_deaf = true;
    started();
    go(60u);
    run();
    CHECK(logged("DOES NOT KEEP") && g_writes <= 6u);
    /* Things that were set otherwise are not ours. */
    for (const auto &[reg, value] : {std::pair{0x12, 0x13}, std::pair{0x13, 0x23}, std::pair{0x14, 0x60},
                                     std::pair{0x16, 0x00}, std::pair{0x1D, 0xD2}, std::pair{0x13, 0xFE}}) {
        reset("malum_charge=3");
        g_chip[reg] = static_cast<uint8_t>(value);
        started();
        go(60u);
        run();
        CHECK(g_writes == 0u && logged("does not know"));
    }
    /* A stop while everything is up, and a thread that comes round once more. */
    reset("malum_charge=3");
    started();
    go(60u);
    run();
    CHECK(limit() == 2500 && chg::quiesce(200u) && limit() == 500 && current() == 500);
    g_writes = 0u;
    g_every = nullptr;
    g_thread(nullptr); /* ends at once */
    CHECK(g_writes == 0u && chg::quiesce(200u) && g_writes == 0u);
    reset("malum_charge=2");
    started();
    go(60u);
    run();
    g_dead = true;
    CHECK(!chg::quiesce(200u));
}

static void plugs() {
    /* Every source, both ways up, with the battery's current as Linux set it. */
    for (const int32_t offer : {500, 1500, 3000, 0})
        for (const uint32_t pin : {1u, 2u}) {
            reset("malum_charge=1 malum_port=1 malum_battery=1", true);
            g_ports = true;
            g_contract = 1500;
            g_chip[0x13] = 0x72u;
            started();
            go(100u, [=](uint32_t look) {
                if (look < 20u) CHECK(g_writes == 0u && g_port_writes == 0u);
                if (look == 20u) g_plugged = false, g_contract = 0;
                if (look > 24u) CHECK(g_port[0x1A] == 0x0Au && g_port[0x1C] == 0x70u && g_port[0x2F] == 0u);
                if (look == 30u) g_plugged = true, g_pin = pin, g_offer = g_really = offer;
                if (look > 30u && look < 38u) CHECK(limit() == 500);
            });
            run();
            CHECK(limit() == (offer < 500    ? 500
                              : offer > 1500 ? 1500
                                             : offer) &&
                  current() == 1500 && g_port_writes == 3u);
            CHECK(g_battery.external && chg::quiesce(200u) && limit() == 500 && current() == 1500);
        }
    /* Without the boot-arg: only reading, and the other way up nothing comes. */
    reset("malum_charge=1", true);
    g_ports = true;
    started();
    go(60u, [](uint32_t look) {
        if (look == 20u) g_plugged = false;
        if (look == 30u) g_plugged = true, g_pin = 2u;
    });
    run();
    CHECK(g_writes == 0u && g_port_writes == 0u && (g_port[0x1E] & 4u) == 0u);
    /* Plugged in again after a second, or for less than a look: the old limit does not stay. */
    for (const bool blink : {false, true}) {
        reset("malum_charge=1 malum_port=1", true);
        g_ports = true;
        started();
        uint32_t sleeps = 0u;
        go(60u, [&](uint32_t look) {
            sleeps = look;
            if (look == 20u) g_plugged = false, g_contract = 0;
            if (look == 21u) g_plugged = true, g_offer = g_really = 500;
        });
        if (blink) {
            const auto second = g_every;
            auto short_looks = std::make_shared<uint32_t>(0u);
            g_every = [=]() mutable { /* gone between two whole seconds */
                                      const bool more = second();
                                      ++*short_looks;
                                      g_plugged = *short_looks != 82u;
                                      g_offer = g_really = *short_looks >= 82u ? 500 : 3000;
                                      g_contract = *short_looks >= 82u ? 0 : 1500;
                                      refresh();
                                      return more;
            };
        }
        run();
        CHECK(limit() == 500);
    }
    /* Plugged in after each of the writes, either way up, and pulled again: always ends well. */
    for (uint32_t after = 1u; after <= 3u; ++after)
        for (const uint32_t pin : {1u, 2u}) {
            reset("malum_charge=1 malum_port=1", true);
            g_ports = true;
            started();
            g_after_port_write = [=] {
                if (g_port_writes == after) g_plugged = true, g_pin = pin, g_offer = g_really = 1500;
            };
            go(120u, [](uint32_t look) {
                if (look == 20u) g_plugged = false, g_contract = 0;
                if (look == 50u) g_plugged = false;
                if (look == 60u) g_plugged = true, g_pin = 3u - g_pin;
            });
            run();
            CHECK(limit() == 1500 && g_port_writes == 3u && !logged("DOES NOT TAKE"));
        }
    /* The same with a cable that has a voltage but says nothing on its pins. */
    for (uint32_t after = 1u; after <= 2u; ++after) {
        reset("malum_charge=1 malum_port=1", true);
        g_ports = true;
        started();
        g_after_port_write = [=] {
            if (g_port_writes == after) g_plugged = true, g_offer = 0;
        };
        go(60u, [](uint32_t look) {
            if (look == 20u) g_plugged = false, g_contract = 0;
        });
        run();
        CHECK(limit() == 500 && g_port_writes == after && !logged("DOES NOT TAKE"));
    }
    /* The port begins to give power, or the chip takes nothing, or it is not as Linux leaves it. */
    reset("malum_charge=1 malum_port=1", true);
    g_ports = true;
    started();
    go(60u, [](uint32_t look) {
        if (look == 20u) g_plugged = false, g_boost = true;
    });
    run();
    CHECK(g_port_writes == 0u && g_writes == 0u);
    reset("malum_charge=1 malum_port=1", true);
    g_ports = true;
    started();
    go(60u, [](uint32_t look) {
        if (look == 20u) g_plugged = false, g_contract = 0;
        if (look == 21u) CHECK(limit() == 500);
        if (look == 21u) g_deaf = true;
    });
    run();
    CHECK(g_port_writes == 3u && logged("DOES NOT TAKE THAT (3 of 3)"));
    for (const auto &[reg, value] :
         {std::pair{0x1A, 0x4Au}, std::pair{0x1A, 0x05u}, std::pair{0x1C, 0x60u}}) {
        reset("malum_charge=1 malum_port=1", true);
        g_ports = true;
        g_port[reg] = static_cast<uint8_t>(value);
        started();
        go(60u, [](uint32_t look) {
            if (look == 20u) g_plugged = false, g_contract = 0;
        });
        run();
        CHECK(g_port_writes == 0u);
    }
}

static uint32_t first_percent;
static void battery() {
    /* Out at 1 A for an hour: 20 % less, one at a time, whatever the voltage does. */
    reset("malum_charge=1 malum_battery=1");
    g_plugged = false;
    g_reading.ma = -1000;
    started();
    uint32_t first = 0u, last = 0u;
    go(3600u, [&](uint32_t look) {
        g_reading.charge_uah = -static_cast<int32_t>(look) * 1000 / 36 * 10;
        g_reading.mv = 3900 - static_cast<int32_t>(look % 7u) * 10;
        if (!g_battery.registered) return;
        if (first == 0u) first = last = g_battery.percent;
        CHECK(g_battery.percent <= last && last - g_battery.percent <= 2u);
        last = g_battery.percent;
    });
    run();
    CHECK(first > 60u && first < 95u && first - last >= 19u && first - last <= 21u);
    CHECK(!g_battery.external && !g_battery.charging && g_battery.installed && g_battery.ma == -1000);
    CHECK(g_battery.minutes > 0 && g_battery.minutes < 300);
    /* Plugged in and charging, then full. */
    reset("malum_charge=1 malum_battery=1", true);
    g_reading.mv = 4340;
    g_reading.ma = 200;
    started();
    go(900u, [](uint32_t look) {
        g_reading.charge_uah = static_cast<int32_t>(look) * 1000;
        if (look > 800u) g_chip[0x4A] = 0x82u;
        if (look > 100u && look < 800u) CHECK(g_battery.percent <= 99u && g_battery.charging);
    });
    run();
    CHECK(g_battery.percent == 100u && g_battery.external && !g_battery.charging);
    /* The guess at the start was wrong: empty long before the count says so. */
    reset("malum_charge=1 malum_battery=1");
    g_plugged = false;
    g_reading.ma = -500;
    started();
    go(500u, [](uint32_t look) { g_reading.mv = look < 30u ? 3900 : 3480; });
    run();
    CHECK(g_battery.percent <= 5u);
    /* Bad readings: at the start, later, for a long time, and a counter that jumps. macOS sees none of it. */
    reset("malum_charge=1 malum_battery=1");
    g_plugged = false;
    started();
    go(900u, [](uint32_t look) {
        g_reading.mv = look < 2u           ? 3100
                       : look % 50u == 7u  ? 0
                       : look % 50u == 9u  ? 3050
                       : look % 50u == 11u ? 9000
                                           : 3900;
        g_reading.ma = look % 50u == 13u ? -30000 : -300;
        g_reading.charge_uah = look % 50u == 15u ? -4000000 : 0;
        g_reading.battery_ok = look % 50u != 17u && (look < 300u || look > 500u);
        g_fresh = look % 50u < 20u || look % 50u > 30u;
        if (!g_reading.battery_ok) g_reading.mv = g_reading.ma = 0;
        if (g_battery.registered)
            CHECK(g_battery.percent >= 65u && g_battery.percent <= 75u && g_battery.mv >= 3000u &&
                  g_battery.mv <= 3900u && g_battery.ma == -300);
    });
    run();
    CHECK(g_battery.updates > 20u);
    /* No readings for ten minutes at 2 A: what the counter then says is true. */
    reset("malum_charge=1 malum_battery=1");
    g_plugged = false;
    g_reading.ma = -2000;
    started();
    go(700u, [](uint32_t look) {
        if (look == 40u) first_percent = g_battery.percent;
        g_reading.battery_ok = look < 50u || look > 650u;
        g_reading.charge_uah = -static_cast<int32_t>(look) * 556;
    });
    run();
    CHECK(first_percent - g_battery.percent >= 6u && first_percent - g_battery.percent <= 9u);
    /* Never a good one: no battery at all. */
    reset("malum_charge=1 malum_battery=1");
    g_reading.mv = 0;
    started();
    go(120u);
    run();
    CHECK(!g_battery.registered && g_battery.updates == 0u);
    /* The count says empty, the voltage does not: not a low battery. */
    reset("malum_charge=1 malum_battery=1");
    g_plugged = false;
    started();
    go(4000u, [](uint32_t look) {
        g_reading.charge_uah = -static_cast<int32_t>(look) * 1300;
        if (g_battery.registered) CHECK(g_battery.percent >= 9u);
    });
    run();
    CHECK(g_battery.percent <= 10u);
    /* As on the device: the voltage stays, the charger loses it for some seconds and says full in between. */
    reset("malum_charge=1 malum_battery=1", true);
    started();
    go(300u, [](uint32_t look) {
        if (look < 100u) return;
        g_lost = look % 7u >= 4u;
        g_chip[0x4A] = g_lost || look % 3u == 0u ? 0x82u : 0x62u;
        g_reading.ma = g_lost ? -1400 : 200;
    });
    run();
    CHECK(g_battery.external && g_battery.supply_changes == 1u && g_battery.charging_changes <= 2u &&
          !g_battery.charging);
    CHECK(g_writes == 0u && logged("loses the supply") && logged("macOS sees a supply, not charging"));
    /* Pulled for good: known after 3 s. For a moment: never. */
    reset("malum_charge=1 malum_battery=1", true);
    started();
    go(200u, [](uint32_t look) {
        g_plugged = look < 100u ? look % 20u != 5u : false;
        if (look > 10u && look < 100u) CHECK(g_battery.external);
        if (look > 106u) CHECK(!g_battery.external);
    });
    run();
    CHECK(!g_battery.external && g_battery.supply_changes == 2u);
    /* The charger says full, at a voltage that is not. */
    reset("malum_charge=1 malum_battery=1", true);
    g_reading.mv = 4266;
    g_reading.ma = -4;
    g_chip[0x4A] = 0xA2u;
    started();
    go(200u);
    run();
    CHECK(g_battery.percent >= 95u && g_battery.percent <= 97u && !g_battery.charging);
    /* Nothing prevents a sleep: no battery. */
    reset("malum_charge=1 malum_battery=1 sleepy");
    started();
    go(60u);
    run();
    CHECK(!g_battery.installed && g_battery.updates == 0u);
    using G = chg::Gauge;
    static_assert(G::minutes(50u, -500) == 300 && G::minutes(50u, 500) == 300 && G::minutes(50u, 20) == -1);
}

static void simulated() {
    for (const char *sim : {"1", "2", "3", "5"}) {
        reset((std::string("malum_charge=2 malum_charge_sim=") + sim).c_str());
        g_plugged = false;
        started();
        go(60u);
        run();
        CHECK(g_writes == 0u && logged("SIMULATED") && logged("going up"));
        CHECK(chg::quiesce(200u) && logged("back at 500 mA: ok"));
    }
}

int main() {
    bare_port();
    what_may_be_written();
    supplies();
    after_linux();
    trouble();
    nine_volts();
    heat_flaps();
    one_refused();
    plugs();
    battery();
    simulated();
    if (g_failures == 0) std::puts("ok");
    return g_failures != 0;
}
