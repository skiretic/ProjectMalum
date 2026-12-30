// SPDX-License-Identifier: MIT
/* Host test of USB Power Delivery. The real mt6893_pd.cpp, mt6893_charge.cpp and mt6893_port_power.cpp run together, each in its
 * own thread, one at a time, against a model of the MT6360's charger, its USB-C controller and a supply. The rules are checked at
 * every ms: never more current than agreed or offered, 9 V only when the charger's input stands them, never a request for
 * another voltage, and never our 5 V against a supply.
 *
 * Hardware facts: sources in drivers/experimental/mt6893/mt6893_pd_proto.hpp. */
#include <condition_variable>
#include <csetjmp>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

#define MALUM_HOST_TEST 1
#include "../drivers/experimental/mt6893/mt6893_charge.cpp"
#include "../drivers/experimental/mt6893/mt6893_pd.cpp"
#include "../drivers/experimental/mt6893/mt6893_port_power.cpp"

static int g_failures = 0;
static std::string g_scene;
#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            if (++g_failures <= 40)                                                                          \
                std::fprintf(stderr, "FAIL %s:%d: %s [%s, %u ms]\n", __FILE__, __LINE__, #cond,              \
                             g_scene.c_str(), model::ms());                                                  \
        }                                                                                                    \
    } while (0)

namespace pd = malum::mt6893_pd;
namespace chg = malum::mt6893_charge;
namespace pp = malum::mt6893_port_power;
namespace safety = malum::mt6893_safety;

namespace model {
constexpr uint32_t five(uint32_t ma) {
    return 100u << 10 | ma / 10u | 1u << 26;
}
constexpr uint32_t fixed(uint32_t mv, uint32_t ma) {
    return mv / 50u << 10 | ma / 10u;
}
uint64_t g_us;
uint32_t ms() {
    return static_cast<uint32_t>(g_us / 1000u);
}

/* One at a time: whoever sleeps gives the turn back. */
struct Thread {
    void (*fn)(void *);
    uint64_t wake_us = 0u;
    bool turn = false, over = false;
    std::jmp_buf out;
    std::thread thread;
};
std::vector<std::unique_ptr<Thread>> g_threads;
std::mutex g_mutex;
std::condition_variable g_condition;
thread_local Thread *t_me;
bool g_ending;

void give_turn(Thread &t) {
    std::unique_lock lock(g_mutex);
    t.turn = true;
    g_condition.notify_all();
    g_condition.wait(lock, [&] { return !t.turn; });
}
void body(Thread *t) {
    t_me = t;
    {
        std::unique_lock lock(g_mutex);
        g_condition.wait(lock, [&] { return t->turn; });
    }
    if (!g_ending && setjmp(t->out) == 0) t->fn(nullptr);
    std::unique_lock lock(g_mutex);
    t->over = true;
    t->turn = false;
    g_condition.notify_all();
}

/* The chips */
uint8_t g_chip[256], g_port[256];
bool g_held, g_dead, g_deaf_floor, g_deaf_ovp;
int32_t g_board_mc;
bool g_bare;
std::string g_log, g_args, g_always;

/* The supply */
struct Supply {
    std::vector<uint32_t> list = {five(2400), fixed(9000, 2450), fixed(20000, 3800)};
    uint32_t resistor = 3u, pin = 1u;
    int32_t weak_mv = 0;      /* what it gives when it has promised 9 V. 0: that */
    bool talks = true;        /* Power Delivery at all */
    bool mute_accept = false; /* no answer to a request */
    bool mute_ready = false;  /* never says that the voltage is there */
    bool refuses_nine = false, waits = false;
    bool looks_like_device =
        false; /* a hub whose hard reset takes long, and which shows a device's resistor meanwhile */
    bool keeps_nine = false; /* a hard reset changes nothing */
    bool device = false;     /* a hub: it is the USB device, though it is the supply */
    uint32_t revision = 2u;  /* 3.0 */
    bool always_on = false;  /* an old cable: 5 V, whatever our pins do */
};
Supply g_supply;
bool g_plugged;
struct Event {
    uint64_t at_us;
    std::function<void()> what;
};
std::deque<Event> g_events;
int32_t g_mv;     /* from the supply */
uint32_t g_round; /* events of an earlier plug or reset do not count */
uint32_t g_ids, g_last_seen, g_lists, g_hard_resets, g_resets_by_us, g_requests, g_accepts, g_dr_accepts,
    g_rejects, g_caps;
bool g_contract, g_resetting, g_acknowledged;
/* Seen on the device with a hub that also supplies the power: after a hard reset it takes its voltage away and waits as a sink,
 * until it has seen a source's resistor. */
bool g_waits_as_sink;
uint32_t g_opens, g_lose_every, g_transfers; /* 0: no transfer is lost */
uint32_t g_pd_transfers;                     /* by the thread of mt6893_pd.cpp */
uint64_t g_source_us, g_voltage_us;          /* 0: no voltage */
int32_t g_agreed_mv, g_agreed_ma, g_highest_mv;
uint64_t g_request_by_us; /* 0: none awaited */
uint64_t g_floor_wrong_us, g_two_us, g_open_us;
bool g_quiet_mv;           /* nobody was told of the voltage */
uint32_t g_slow_us = 150u; /* a transfer */

int32_t limit() {
    return chg::input_ma(g_chip[0x13]);
}
int32_t floor_now() {
    return chg::floor_mv(g_chip[0x16]);
}
bool boost() {
    return (g_chip[0x11] & 1u) != 0u;
}
void later(uint32_t us, std::function<void()> what) {
    const uint32_t round = g_round;
    g_events.push_back({g_us + us, [=] {
                            if (round == g_round) what();
                        }});
}
uint16_t alerts() {
    return static_cast<uint16_t>(g_port[0x10] | g_port[0x11] << 8);
}
void alert(uint32_t bits) {
    g_port[0x10] |= static_cast<uint8_t>(bits);
    g_port[0x11] |= static_cast<uint8_t>(bits >> 8);
}
/* From the supply to the port: true if the port acknowledged it. */
bool deliver(uint16_t header, const std::vector<uint32_t> &objects, bool broken_count = false) {
    if (!g_plugged || (g_port[0x2F] & 1u) == 0u || g_mv == 0) return false;
    if ((alerts() & 1u << 2) != 0u) return false; /* the last one is still there */
    g_port[0x30] = static_cast<uint8_t>(3u + 4u * objects.size() + (broken_count ? 5u : 0u));
    g_port[0x31] = 0u;
    g_port[0x32] = static_cast<uint8_t>(header);
    g_port[0x33] = static_cast<uint8_t>(header >> 8);
    for (size_t i = 0u; i < 4u * objects.size(); ++i)
        g_port[0x34 + i] = static_cast<uint8_t>(objects[i / 4u] >> 8u * (i % 4u));
    alert(1u << 2);
    return true;
}
bool g_supply_is_host;
bool say(uint32_t type, const std::vector<uint32_t> &objects = {}) {
    const uint16_t header = static_cast<uint16_t>(type | (g_supply_is_host ? 1u << 5 : 0u) |
                                                  (g_supply.revision - (type > 31u)) << 6 | 1u << 8 |
                                                  g_ids << 9 | objects.size() << 12);
    if (!deliver(header, objects)) return false;
    g_ids = (g_ids + 1u) & 7u;
    return true;
}
void voltage_on();
void hard_reset(bool by_us) {
    ++g_hard_resets;
    g_resets_by_us += by_us;
    if (by_us && !g_supply.talks) return;
    if (by_us && g_supply.keeps_nine) return;
    ++g_round;
    g_resetting = true;
    g_contract = false;
    g_request_by_us = 0u;
    if (!by_us && (g_port[0x2F] & 0x20u) != 0u) {
        alert(1u << 3);
        g_port[0x2F] = 0u;
    }
    later(30000u, [] { g_mv = 0; });
    if (g_supply.device) {
        g_waits_as_sink = true;
        return;
    }
    later(g_supply.looks_like_device ? 4500000u : 730000u, [] { voltage_on(); });
}
void send_list(uint32_t left) {
    if (!g_plugged || g_acknowledged || !g_supply.talks) return;
    if (say(1u, g_supply.list)) {
        ++g_lists;
        g_acknowledged = true;
        g_request_by_us = g_us + 27000u;
        return;
    }
    if (left != 0u) later(150000u, [=] { send_list(left - 1u); });
}
void voltage_on() {
    if (g_port[0x1A] == 0x05u || g_port[0x1A] == 0x0Fu) return; /* it does not see a sink */
    g_resetting = g_acknowledged = false;
    g_mv = 5000;
    g_ids = 0u;
    g_last_seen = 8u;
    g_supply_is_host = !g_supply.device;
    g_agreed_mv = 5000;
    g_agreed_ma = 0;
    later(150000u, [] { send_list(50u); });
}
void plug(const Supply &s) {
    ++g_round;
    g_supply = s;
    g_plugged = true;
    g_contract = g_waits_as_sink = false;
    g_request_by_us = 0u;
    g_open_us = 0u;
    later(150000u, [] { voltage_on(); });
}
void unplug() {
    ++g_round;
    g_plugged = g_contract = g_resetting = false;
    g_mv = 0;
    g_request_by_us = 0u;
}
/* Our resistors, as the supply sees them. The times are the hub's. */
void pins_changed(uint8_t before, uint8_t now) {
    if (now == before || !g_plugged || g_supply.always_on || g_supply.keeps_nine) return;
    if (now == 0x0Fu || now == 0x05u) {
        if (now == 0x0Fu) ++g_opens;
        g_source_us = now == 0x05u ? g_us : 0u;
        ++g_round;
        g_resetting = true;
        g_request_by_us = 0u;
        if (g_mv != 0) later(170000u, [] { g_mv = 0, g_contract = false; });
        return;
    }
    if (before == 0x05u && g_us - g_source_us >= 200000u) g_waits_as_sink = false;
    if (g_waits_as_sink) return;
    ++g_round;
    if (g_mv != 0) g_mv = 0, g_contract = false; /* too short: the same, only sooner */
    later(before == 0x05u ? 800000u : 160000u, [] { voltage_on(); });
}
/* From the port to the supply. */
void heard(uint16_t header, uint32_t object) {
    const uint32_t type = header & 31u, n = header >> 12 & 7u, id = header >> 9 & 7u;
    CHECK((header & 1u << 8) == 0u && (header >> 6 & 3u) == 1u); /* a sink, revision 2.0 */
    /* A supply without voltage has said nothing yet: this answers the one that was pulled out a moment ago. */
    if (g_mv == 0) return;
    if (id == g_last_seen) return;
    g_last_seen = id;
    if (n == 1u && type == 2u) {
        ++g_requests;
        const uint32_t at = object >> 28;
        CHECK(at >= 1u && at <= g_supply.list.size());
        if (at == 0u || at > g_supply.list.size()) return;
        CHECK(g_us <= g_request_by_us || g_request_by_us == 0u);
        g_request_by_us = 0u;
        const uint32_t o = g_supply.list[at - 1u];
        const auto mv = static_cast<int32_t>((o >> 10 & 0x3FFu) * 50u),
                   most = static_cast<int32_t>((o & 0x3FFu) * 10u);
        const auto ma = static_cast<int32_t>((object & 0x3FFu) * 10u);
        CHECK((mv == 5000 || mv == 9000) && o >> 30 == 0u && ma <= most && ma <= (mv == 9000 ? 2000 : 3000));
        CHECK(limit() <= 500 && floor_now() == 4400);
        if (mv == 9000) CHECK((g_chip[0x61] & 0x60u) == 0x40u);
        if (g_supply.mute_accept) return;
        if (mv == 9000 && g_supply.refuses_nine) return later(2000u, [] { say(4u); });
        if (g_supply.waits) return later(2000u, [] { say(12u); });
        later(2000u, [=] {
            if (!say(3u)) return;
            ++g_accepts;
            later(30000u, [=] {
                g_mv = mv == 9000 && g_supply.weak_mv != 0 ? g_supply.weak_mv : mv;
                g_agreed_mv = mv;
                g_agreed_ma = ma;
                g_contract = true;
            });
            if (!g_supply.mute_ready) later(100000u, [] { say(6u); });
        });
    } else if (n == 0u && type == 3u) {
        ++g_dr_accepts;
    } else if (n == 0u && type == 4u) {
        ++g_rejects;
    } else if (n == 2u && type == 4u) {
        ++g_caps;
    } else {
        CHECK(false);
    }
}
void transmit(uint8_t how) {
    if (how == 0x05u) {
        g_port[0x2F] = 0u;
        alert(1u << 4 | 1u << 6);
        if (g_plugged) hard_reset(true);
        return;
    }
    CHECK(how == 0x30u && g_port[0x51] == 2u + 4u * (g_port[0x53] >> 4 & 7u));
    const auto header = static_cast<uint16_t>(g_port[0x52] | g_port[0x53] << 8);
    uint32_t object = 0u;
    std::memcpy(&object, g_port + 0x54, 4u);
    if (!g_plugged || !g_supply.talks || g_mv == 0 || g_resetting)
        return void(g_events.push_back({g_us + 3000u, [] { alert(1u << 4); }}));
    g_events.push_back({g_us + 1000u, [=] {
                            alert(1u << 6);
                            if (g_plugged) heard(header, object);
                        }});
}

void refresh() {
    const bool found = g_plugged && (g_port[0x1A] >> (g_supply.pin == 2u ? 2u : 0u) & 3u) == 2u;
    const int32_t mv = g_mv != 0 ? g_mv : boost() ? 5050 : 0;
    const int32_t at_charger = mv - (limit() < 3000 ? limit() : 3000) / 5; /* 200 mOhm */
    const int32_t most = (int32_t[]){5500, 6500, 11000, 14500}[g_chip[0x61] >> 5 & 3u];
    /* Seen on the device: the charger has a new supply 0.12 s after the port. */
    if (mv <= 4000)
        g_voltage_us = 0u;
    else if (g_voltage_us == 0u)
        g_voltage_us = g_us;
    const bool good = mv > 4000 && mv < most && g_us - g_voltage_us >= 120000u;
    g_chip[0xE0] =
        static_cast<uint8_t>((good ? 0x80u : 0u) | (good && at_charger < floor_now() ? 0x40u : 0u));
    g_port[0x1E] = static_cast<uint8_t>(0x08u | (mv > 4000 ? 4u : 0u));
    g_port[0x1D] = found ? static_cast<uint8_t>(g_supply.resistor << (g_supply.pin == 2u ? 2u : 0u))
                   : g_port[0x1A] == 0x05u ? 0u
                                           : 0x10u;
    if (g_plugged && g_resetting && g_mv == 0 && g_supply.looks_like_device)
        g_port[0x1D] = g_port[0x1A] == 0x05u ? 0x02u : 0x10u;
    if (g_port[0x1A] == 0x0Fu) g_port[0x1D] = 0u;
    if (g_plugged && g_waits_as_sink && g_port[0x1A] == 0x05u) g_port[0x1D] = 0x09u;
    if (!g_bare && found) { /* Linux's driver has told the chip that we are the sink */
        g_port[0x1D] |= 0x10u;
        g_port[0x1E] |= 1u;
    }
}
/* Every ms. */
void rules() {
    if (g_mv > g_highest_mv) g_highest_mv = g_mv;
    CHECK(!(boost() && g_plugged));
    CHECK(limit() <= 2500 && chg::current_ma(g_chip[0x17]) <= 1500 && g_chip[0x14] == 0x5Au);
    if (g_mv > 5500) {
        CHECK((g_chip[0x61] & 0x60u) == 0x40u && limit() <= 2000);
        CHECK(!g_contract || limit() <= (g_agreed_ma < 500 ? 500 : g_agreed_ma));
    } else if (g_contract && g_agreed_mv == 5000)
        CHECK(limit() <= (g_agreed_ma < 500 ? 500 : g_agreed_ma));
    /* With 5 V there again the charger must not stay behind its floor for 9 V. */
    const bool wrong = g_mv == 5000 && !g_quiet_mv && floor_now() > 5000 && !g_dead && !g_deaf_floor;
    g_floor_wrong_us = !wrong ? 0u : g_floor_wrong_us == 0u ? g_us : g_floor_wrong_us;
    /* While it looks whether 9 V came, a little longer. */
    /* Behind that floor the charger only takes nothing. 120 ms happen: two of 1500 seeds. */
    CHECK(g_floor_wrong_us == 0u ||
          g_us - g_floor_wrong_us <= (pd::agreed().talk == chg::Talk::Busy ? 1200000u : 200000u));
}
void one_ms() {
    g_us = (g_us / 1000u + 1u) * 1000u;
    for (size_t i = 0u; i < g_events.size();) {
        if (g_events[i].at_us > g_us) {
            ++i;
            continue;
        }
        const auto what = g_events[i].what;
        g_events.erase(g_events.begin() + static_cast<long>(i));
        what();
    }
    if (g_request_by_us != 0u && g_us > g_request_by_us) hard_reset(false);
    refresh();
    rules();
}
/* So many ms; `every` before each of them. */
void go(uint32_t for_ms, const std::function<void(uint32_t)> &every = {}) {
    const uint32_t from = ms();
    while (ms() - from < for_ms) {
        if (every) every(ms() - from);
        one_ms();
        for (size_t i = 0u; i < g_threads.size(); ++i) {
            Thread &t = *g_threads[i];
            if (!t.over && t.wake_us <= g_us) give_turn(t);
        }
    }
}
void end() {
    g_ending = true;
    for (auto &t : g_threads) {
        if (!t->over) give_turn(*t);
        t->thread.join();
    }
    g_threads.clear();
    g_ending = false;
}
void reset(const char *scene, const char *more = "", bool bare = true) {
    end();
    g_scene = scene;
    std::memset(g_chip, 0, sizeof(g_chip));
    std::memset(g_port, 0, sizeof(g_port));
    g_chip[0x12] = 0x1Bu;
    g_chip[0x13] = bare ? 0x22u : 0x72u;
    g_chip[0x14] = 0x5Au;
    g_chip[0x15] = 0x67u;
    g_chip[0x16] = bare ? 0x0Du : 0x0Bu;
    g_chip[0x17] = bare ? 0x10u : 0x38u;
    g_chip[0x1A] = 0x5Bu;
    g_chip[0x1D] = 0x52u;
    g_chip[0x61] = 0x25u;
    g_port[0x1A] = 0x0Au;
    g_port[0x1C] = 0x70u;
    g_port[0x8F] = 0x7Au;
    g_port[0x1F] = 0x80u;
    g_port[0x2E] = 0x02u;
    g_port[0x2F] = bare ? 0u : 0x21u;
    ++g_round;
    g_events.clear();
    g_supply = {};
    g_plugged = g_contract = g_resetting = g_acknowledged = g_held = g_dead = g_deaf_floor = g_deaf_ovp =
        false;
    g_waits_as_sink = false;
    g_voltage_us = 0u;
    g_opens = g_lose_every = g_transfers = 0u;
    g_mv = g_highest_mv = g_agreed_mv = g_agreed_ma = 0;
    g_lists = g_hard_resets = g_resets_by_us = g_requests = g_accepts = g_dr_accepts = g_rejects = g_caps =
        0u;
    g_request_by_us = g_floor_wrong_us = 0u;
    g_us = 5000000u;
    g_board_mc = 38000;
    g_bare = bare;
    g_slow_us = 150u;
    g_log.clear();
    g_args = std::string(" malum_charge=3 malum_port=1 malum_pd=1 ") + g_always + more + " ";
    chg::g = {};
    pd::g_enabled = pd::g_stopping = pd::g_talk = pd::g_ma = pd::g_active = pd::g_lines = 0u;
    pd::g_sink = {};
    pd::g_prepared = pd::g_eleven = pd::g_owed = false;
    pd::g_calm = false;
    pp::g_started = pp::g_stopping = pp::g_ours = pp::g_asking = 0u;
    pp::g_alive_us = 0u;
    refresh();
}
void start() {
    pd::start();
    chg::start();
    pp::start();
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
    CHECK(length != 0u && length <= 16u && (address == 0x34u || address == 0x4Eu));
    g_us += g_slow_us;
    g_pd_transfers += t_me && t_me->fn == pd::run;
    refresh();
    if (g_dead || (g_lose_every != 0u && ++g_transfers % g_lose_every == 0u)) return false;
    std::memcpy(data, (address == 0x34u ? g_chip : g_port) + reg, length);
    empty_.read(address, reg, *data);
    return true;
}
bool Session::write(uint8_t address, const uint8_t *data, uint32_t length) noexcept {
    const bool on = address == 0x34u && length == 2u && empty_.take(data[0], data[1]);
    CHECK(length <= 16u && (on || write_allowed(Bus::I2c5, address, data, length)));
    g_us += g_slow_us;
    if (g_dead || (g_lose_every != 0u && ++g_transfers % g_lose_every == 0u)) return false;
    const uint8_t pins = g_port[0x1A];
    if (address == 0x34u) {
        if (g_deaf_floor && data[0] == 0x16u && data[1] == 0x4Fu) return true;
        if (g_deaf_ovp && data[0] == 0x61u) return true;
        g_chip[data[0]] = data[1];
    } else if (data[0] == 0x10u) {
        g_port[0x10] &= static_cast<uint8_t>(~data[1]);
        g_port[0x11] &= static_cast<uint8_t>(~data[2]);
    } else {
        std::memcpy(g_port + data[0], data + 1, length - 1u);
        if (data[0] == 0x50u) transmit(data[1]);
        /* Seen on the device: EF right after E8 was written, while a source sends its lists. */
        if (data[0] == 0xCEu && g_plugged && g_mv != 0 && g_supply.talks) g_port[0xCE] |= 7u;
        if (data[0] == 0x1Au) pins_changed(pins, data[1]);
    }
    refresh();
    rules();
    return true;
}
} // namespace malum::mt6893_i2c
namespace malum::mt6893_safety {
bool from_bootloader() noexcept {
    return g_bare;
}
bool without_linux() noexcept {
    return g_bare;
}
bool second_charger_off() noexcept {
    return true;
}
Reading last_reading() noexcept {
    Reading r = {};
    r.protects = r.soc_ok = r.board_ok = r.battery_ok = true;
    r.soc_mc = 50000;
    r.board_mc = g_board_mc;
    r.mv = 3900;
    r.ma = -300;
    r.now_ms = ms();
    r.at_ms = r.now_ms - 100u;
    return r;
}
} // namespace malum::mt6893_safety
namespace malum::mt6893_awake {
bool hold() noexcept {
    return true;
}
} // namespace malum::mt6893_awake

extern "C" {
static int g_object;
malum::IOService *kpi_IOPMPowerSource_powerSource() {
    return reinterpret_cast<malum::IOService *>(&g_object);
}
void kpi_IOPMPowerSource_setExternalConnected(malum::IOService *, bool) {}
void kpi_IOPMPowerSource_setExternalChargeCapable(malum::IOService *, bool) {}
void kpi_IOPMPowerSource_setBatteryInstalled(malum::IOService *, bool) {}
void kpi_IOPMPowerSource_setIsCharging(malum::IOService *, bool) {}
void kpi_IOPMPowerSource_setCurrentCapacity(malum::IOService *, uint32_t) {}
void kpi_IOPMPowerSource_setMaxCapacity(malum::IOService *, uint32_t) {}
void kpi_IOPMPowerSource_setTimeRemaining(malum::IOService *, int32_t) {}
void kpi_IOPMPowerSource_setAmperage(malum::IOService *, int32_t) {}
void kpi_IOPMPowerSource_setVoltage(malum::IOService *, uint32_t) {}
void kpi_IOPMPowerSource_updateStatus(malum::IOService *) {}
malum::IOService *kpi_IOService_getResourceService() {
    return reinterpret_cast<malum::IOService *>(&g_object);
}
bool kpi_IOService_attach(malum::IOService *, malum::IOService *) {
    return true;
}
bool kpi_IOService_start(malum::IOService *, malum::IOService *) {
    return true;
}
void kpi_IOService_registerService(malum::IOService *, malum::IOOptionBits) {}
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
    *t = g_us;
}
void kpi_absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns) {
    *ns = t * 1000u;
}
void kpi_IOSleep(unsigned for_ms) {
    CHECK(!g_held);
    Thread *const me = t_me;
    if (!me) return go(for_ms); /* a stop, from the test itself */
    me->wake_us = g_us + for_ms * 1000u;
    std::unique_lock lock(g_mutex);
    me->turn = false;
    g_condition.notify_all();
    g_condition.wait(lock, [&] { return me->turn; });
    lock.unlock();
    if (g_ending) std::longjmp(me->out, 1);
}
void *kpi_IOCreateThread(malum::IOThreadFunc fn, void *) {
    g_threads.push_back(std::make_unique<Thread>());
    Thread *const t = g_threads.back().get();
    t->fn = fn;
    t->thread = std::thread(body, t);
    return t;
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
static bool at_nine() {
    return g_mv == 9000 && g_contract && floor_now() == 7800 && pd::agreed().talk == chg::Talk::Nine;
}

static void good() {
    reset("off");
    g_args = " malum_charge=3 malum_port=1 ";
    plug({});
    start();
    go(40000u);
    CHECK(!pd::enabled() && g_highest_mv == 5000 && limit() == 2500 && g_port[0x2F] == 0u &&
          g_chip[0x61] == 0x25u);
    for (const uint32_t pin : {1u, 2u})
        for (const bool device : {false, true})
            for (const uint32_t late :
                 {0u, 20000u}) { /* there before the start, long enough to have given up asking; or later */
                reset(device ? "a hub" : "a charger");
                Supply s;
                s.pin = pin;
                s.device = device;
                if (late == 0u) {
                    plug(s);
                    go(10000u);
                    CHECK(g_lists == 0u);
                }
                start();
                if (late != 0u) go(late);
                if (late != 0u) plug(s);
                go(3000u);
                CHECK(late == 0u ||
                      (g_hard_resets == 0u && at_nine())); /* a new plug: at once, without a reset */
                go(20000u);
                CHECK(at_nine() && limit() == 2000 && g_highest_mv == 9000 && g_agreed_ma == 2000 &&
                      logged("agreed: 9 V"));
                CHECK(g_hard_resets == 0u && g_opens == (late == 0u ? 1u : 0u) && g_requests == 1u);
                CHECK(g_port[0x1A] == 0x0Au);
                CHECK(g_port[0x19] == pin - 1u && g_port[0x2E] == (device ? 0x0Au : 0x02u));
                CHECK(chg::current_ma(g_chip[0x17]) == 1500 && logged("agreed 9 V"));
                go(120000u); /* and it stays */
                CHECK(at_nine() && limit() == 2000 && g_requests == 1u);
            }
}

/* What the source has decides. */
static void lists() {
    struct Case {
        const char *name;
        std::vector<uint32_t> list;
        int32_t mv, ma;
    };
    const Case cases[] = {
        {"only 5 V, 1.5 A", {five(1500)}, 5000, 1500},
        {"only 5 V, 3 A", {five(3000)}, 5000, 3000},
        {"no 9 V but 12, 15, 20",
         {five(3000), fixed(12000, 3000), fixed(15000, 3000), fixed(20000, 3000)},
         5000,
         3000},
        {"9 V, 1.34 A", {five(500), fixed(9000, 1340), fixed(20000, 1000)}, 9000, 1340},
        {"9 V, 1 A", {five(3000), fixed(9000, 1000)}, 5000, 3000},
        {"9 V last of seven",
         {five(3000), fixed(12000, 3000), fixed(15000, 3000), fixed(20000, 3000), 3u << 30 | 0x1234u,
          1u << 30 | 0x5678u, fixed(9000, 3000)},
         9000,
         2000},
        {"9 V as a variable supply or a battery only",
         {five(3000), 2u << 30 | fixed(9000, 3000), 1u << 30 | fixed(9000, 3000)},
         5000,
         3000},
    };
    for (const Case &c : cases) {
        reset(c.name);
        Supply s;
        s.list = c.list;
        start();
        go(3000u);
        plug(s);
        go(30000u);
        CHECK(g_contract && g_agreed_mv == c.mv && g_agreed_ma == c.ma && g_highest_mv == c.mv);
        CHECK(limit() == (c.ma > 2500                ? 2500
                          : c.ma / 250 * 250 == c.ma ? c.ma
                                                     : c.ma / 50 * 50) &&
              g_hard_resets == 0u);
        CHECK(floor_now() == (c.mv == 9000 ? 7800 : 4400));
    }
    for (const auto &bad :
         {std::vector<uint32_t>{fixed(9000, 3000)}, std::vector<uint32_t>{fixed(20000, 3000), five(3000)}}) {
        reset("a list that does not begin with 5 V");
        Supply s;
        s.list = bad;
        start();
        go(3000u);
        plug(s);
        go(60000u);
        CHECK(g_highest_mv == 5000 && g_requests == 0u && limit() >= 500 && floor_now() == 4400);
    }
}

static void bad_supplies() {
    struct Case {
        const char *name;
        std::function<void(Supply &)> how;
        int32_t mv;
    };
    const Case cases[] = {
        {"no Power Delivery", [](Supply &s) { s.talks = false; }, 5000},
        {"an old cable", [](Supply &s) { s.talks = false, s.always_on = true; }, 5000},
        {"never answers a request", [](Supply &s) { s.mute_accept = true; }, 5000},
        {"never says that it is ready", [](Supply &s) { s.mute_ready = true; }, 5000},
        {"refuses 9 V", [](Supply &s) { s.refuses_nine = true; }, 5000},
        {"always says wait", [](Supply &s) { s.waits = true; }, 5000},
        {"promises 9 V and gives 5", [](Supply &s) { s.weak_mv = 5000; }, 5000},
        {"promises 9 V and gives 7", [](Supply &s) { s.weak_mv = 7000; }, 5000},
    };
    for (const Case &c : cases) {
        reset(c.name);
        Supply s;
        c.how(s);
        start();
        go(3000u);
        plug(s);
        go(90000u);
        CHECK(g_mv == c.mv && floor_now() == 4400 && limit() >= 1500 && g_hard_resets <= 4u &&
              g_opens <= 4u && g_port[0x1A] == 0x0Au);
        const uint32_t before = g_hard_resets;
        go(60000u);
        CHECK(g_hard_resets == before && g_mv == c.mv); /* and then it is quiet */
    }
    /* It knows no hard reset and stays at 9 V, though it never said ready: little is taken until it is unplugged. */
    reset("stays at 9 V");
    Supply s;
    s.mute_ready = s.keeps_nine = true;
    start();
    go(3000u);
    plug(s);
    go(60000u);
    CHECK(g_mv == 9000 && limit() == 500 && logged("DOES NOT GO BACK") && (g_chip[0x61] & 0x60u) == 0x40u);
    unplug();
    go(5000u);
    plug({});
    go(20000u);
    CHECK(at_nine());
}

/* While 9 V are there. */
static void surprises() {
    const auto nine = [](const char *scene) {
        reset(scene);
        start();
        go(3000u);
        plug({});
        go(20000u);
        CHECK(at_nine() && limit() == 2000);
    };
    nine("a hard reset by the supply");
    hard_reset(false);
    go(15000u);
    CHECK(at_nine() && limit() == 2000 && g_hard_resets == 1u);
    nine("a hard reset by a hub, which then waits as a sink");
    g_supply.device = true;
    hard_reset(false);
    go(25000u);
    CHECK(at_nine() && limit() == 2000 && g_hard_resets == 1u && g_port[0x1A] == 0x0Au);
    nine("a long reset of something that looks like a device");
    g_supply.looks_like_device = true;
    hard_reset(false);
    go(20000u);
    CHECK(at_nine() && limit() == 2000);
    nine("a new list, without 9 V");
    g_supply.list = {five(1500)};
    CHECK(say(1u, g_supply.list));
    go(15000u);
    CHECK(g_mv == 5000 && floor_now() == 4400 && limit() == 1500 && g_hard_resets == 0u);
    nine("a new list, with less");
    g_supply.list = {five(3000), fixed(9000, 1500)};
    CHECK(say(1u, g_supply.list));
    go(15000u);
    CHECK(at_nine() && limit() == 1500 && g_hard_resets == 0u);
    nine("questions");
    say(8u); /* what can you take */
    go(100u);
    CHECK(g_caps == 1u);
    for (const uint32_t question : {7u, 10u, 11u}) {
        say(question); /* what can you give, change the power's direction, and the cable's 5 V */
        go(100u);
    }
    CHECK(g_rejects == 3u && g_dr_accepts == 0u);
    say(9u); /* the hub wants to be the USB device */
    go(100u);
    CHECK(g_dr_accepts == 1u && g_port[0x2E] == 0x0Au);
    g_supply_is_host = false;
    say(9u); /* and back: no */
    go(100u);
    CHECK(g_dr_accepts == 1u && g_rejects == 4u && g_port[0x2E] == 0x0Au);
    for (const uint32_t ignored : {2u, 5u, 1u, 14u, 16u, 31u})
        say(ignored), go(100u);
    say(15u, {0xFF008001u});
    go(100u);
    say(3u, {1u << 28}); /* a test pattern */
    go(1000u);
    CHECK(at_nine() && limit() == 2000 && g_hard_resets == 0u && g_requests == 1u);
    /* The same message twice, as when our acknowledgment was lost. */
    g_ids = (g_ids + 7u) & 7u;
    say(8u);
    go(100u);
    CHECK(g_caps == 1u);
    /* A count that does not fit, and the bit of a longer message. */
    CHECK(deliver(static_cast<uint16_t>(1u | 1u << 6 | 1u << 8 | g_ids << 9 | 1u << 12), {five(500)}, true));
    go(100u);
    CHECK(deliver(static_cast<uint16_t>(1u | 1u << 6 | 1u << 8 | g_ids << 9 | 1u << 12 | 1u << 15),
                  {five(500)}));
    go(1000u);
    CHECK(at_nine() && g_requests == 1u);
    nine("a soft reset");
    g_ids = 0u;
    say(13u);
    g_last_seen = 8u;
    g_acknowledged = false;
    later(20000u, [] { send_list(10u); });
    go(15000u);
    CHECK(at_nine() && limit() == 2000 && g_hard_resets == 0u && g_requests == 2u);

    nine("the chips are silent for two seconds, and the supply resets meanwhile");
    g_dead = true;
    go(1000u);
    hard_reset(false);
    go(1000u);
    g_dead = false;
    go(20000u);
    CHECK(at_nine() && limit() == 2000);
    nine("it goes to 5 V without a word");
    g_mv = 5000;
    g_contract = false;
    g_quiet_mv = true;
    go(90000u);
    g_quiet_mv = false;
    CHECK(g_mv == 5000 && floor_now() == 4400 && limit() >= 2000 && logged("sees no 9 V any more"));
    nine("hot");
    g_board_mc = 58000;
    go(5000u);
    CHECK(limit() == 500 && at_nine());
    g_board_mc = 40000;
    go(20000u);
    CHECK(limit() == 2000);

    for (const bool ovp : {false, true}) {
        reset(ovp ? "the charger does not take its limit for 9 V"
                  : "the charger does not take the floor for 9 V");
        (ovp ? g_deaf_ovp : g_deaf_floor) = true;
        start();
        go(3000u);
        plug({});
        go(60000u);
        CHECK(g_mv == 5000 && limit() >= 500 && floor_now() == 4400 && logged("NOT WRITTEN"));
        CHECK(!ovp || (g_highest_mv == 5000 && g_opens == 0u && g_hard_resets == 0u && limit() == 2500));
    }
    for (const uint32_t every : {37u, 101u}) {
        reset("some transfers are lost");
        start();
        go(3000u);
        Supply s;
        s.device = true;
        plug(s);
        g_lose_every = every;
        go(60000u);
        g_lose_every = 0u;
        go(60000u);
        CHECK(g_mv == (at_nine() ? 9000 : 5000) && limit() >= 1500 && g_port[0x1A] == 0x0Au);
    }
    /* After Linux: nothing before its supply has been unplugged. */
    reset("after Linux", "", false);
    g_plugged = true;
    g_mv = 5000;
    g_contract = false;
    go(200u); /* it has been there for long */
    start();
    go(20000u);
    CHECK(g_requests == 0u && g_hard_resets == 0u && g_port[0x2F] == 0x21u && limit() == 1500);
    unplug();
    go(6000u);
    plug({});
    go(20000u);
    CHECK(at_nine());
}

/* While 9 V are there, most looks are one transfer. A supply still gets its answers in time: surprises(), any_moment(). */
static void few_transfers() {
    for (const uint32_t mv : {9000u, 5000u}) {
        reset(mv == 9000u ? "transfers at 9 V" : "transfers at 5 V by contract");
        g_slow_us = 32u; /* measured */
        start();
        go(3000u);
        Supply s;
        if (mv == 5000u) s.list = {five(3000)};
        plug(s);
        go(20000u);
        CHECK(g_mv == static_cast<int32_t>(mv) && g_contract);
        const uint32_t before = g_pd_transfers;
        go(10000u);
        const uint32_t n = g_pd_transfers - before;
        CHECK(n >= 900u && n <= 2200u); /* it was 5000 to 6000 */
    }
}

/* A plug pulled at 9 V, and a supply with only 5 V, 500 mA there at once, sooner than a hand can do it and before the driver has
 * noticed. Until the new one has offered something the charger takes at most 500 mA, or nothing, behind its floor of 7.8 V. */
static void swapped() {
    for (uint32_t away = 0u; away < 150u; away += 7u) {
        reset(("another supply after " + std::to_string(away) + " ms").c_str());
        start();
        go(2500u);
        plug({});
        go(20000u + away % 50u);
        CHECK(at_nine());
        unplug();
        go(away);
        Supply weak;
        weak.list = {five(500)};
        plug(weak);
        ++g_round;
        voltage_on();
        go(20000u, [](uint32_t) {
            CHECK(g_mv > 5000 || floor_now() > 5000 || limit() <= 500 ||
                  pd::agreed().talk == chg::Talk::None);
            CHECK(!g_contract || g_agreed_mv != 5000 || floor_now() > 5000 || limit() <= 500);
        });
        CHECK(g_mv == 5000 && floor_now() == 4400 && limit() >= 500);
    }
}

/* Pulled at any moment, and plugged in again after any time. */
static void any_moment() {
    for (uint32_t at = 0u; at < 1400u; at += at < 700u ? 3u : 37u) {
        reset(("pulled after " + std::to_string(at) + " ms").c_str());
        start();
        go(2500u);
        plug({});
        go(150u + at);
        unplug();
        go(at % 5u == 0u ? 4000u : at % 5u == 1u ? 1u : at * 7u % 900u);
        const bool gone = g_port[0x2F] == 0u;
        CHECK(at % 5u != 0u || (gone && g_chip[0x61] == 0x25u && limit() == 500 && floor_now() <= 4500));
        plug({});
        go(25000u);
        CHECK(at_nine() && limit() == 2000);
    }
}

static void stops() {
    /* At any moment. Then 5 V or nothing, the port deaf, the charger as at the start. */
    for (uint32_t at = 0u; at < 20000u; at += at < 700u ? 7u : 1900u) {
        reset(("a stop after " + std::to_string(at) + " ms").c_str());
        start();
        go(2500u);
        plug({});
        go(150u + at);
        const uint32_t before = ms();
        CHECK(pp::quiesce(200u));
        CHECK(pd::quiesce(1500u) && chg::quiesce(200u));
        CHECK(ms() - before <= 1600u && g_mv <= 5000 && limit() == 500 && floor_now() == 4400);
        CHECK(g_port[0x2F] == 0u && g_chip[0x61] == 0x25u && g_port[0x1A] == 0x0Au);
        go(200u);
        CHECK(g_mv <= 5000);
    }
    reset("a stop, and no answer any more");
    start();
    go(2500u);
    plug({});
    go(20000u);
    g_supply.mute_accept = true;
    CHECK(at_nine() && pd::quiesce(1500u) && g_mv < 5500 && g_opens >= 1u);
    reset("a stop, and it stays at 9 V");
    start();
    go(2500u);
    plug({});
    go(20000u);
    g_supply.mute_accept = g_supply.keeps_nine = true;
    CHECK(at_nine() && !pd::quiesce(1500u) && limit() == 500 && logged("NOT CONFIRMED"));
    reset("no time");
    start();
    go(2500u);
    plug({});
    go(20000u);
    pd::back_to_five(50u);
    CHECK(at_nine() == false && limit() == 500 && floor_now() == 4400);
    go(200u);
    CHECK(g_mv == 0);
    reset("macOS hangs");
    start();
    go(2500u);
    plug({});
    go(20000u);
    end();
    go(60000u); /* rules() goes on */
    CHECK(g_mv == 9000 && limit() == 2000 && floor_now() == 7800);
}

/* Anything in any order. Only the rules count, and that a good supply comes to 9 V at the end. */
static void chaos_one(uint32_t seed) {
    {
        reset(("chaos " + std::to_string(seed)).c_str());
        std::mt19937 r(seed);
        start();
        go(1000u);
        for (uint32_t i = 0u; i < 60u; ++i) {
            const uint32_t what = r() % 10u;
            if (what == 0u) unplug();
            if (what <= 2u && !g_plugged) {
                Supply s;
                s.pin = 1u + r() % 2u;
                s.device = r() % 2u;
                s.always_on = r() % 8u == 0u;
                s.mute_accept = r() % 8u == 0u;
                s.mute_ready = r() % 8u == 0u;
                s.refuses_nine = r() % 8u == 0u;
                s.waits = r() % 8u == 0u;
                s.talks = r() % 8u != 0u;
                if (r() % 6u == 0u) s.list = {five(500 + r() % 26u * 100u)};
                plug(s);
            }
            if (what == 3u && g_mv != 0) hard_reset(false);
            if (what == 4u && g_mv != 0) deliver(static_cast<uint16_t>((r() & 0x0FFFu) | 1u << 8), {});
            if (what == 5u && g_mv != 0) say(r() % 32u);
            if (what == 6u && g_mv != 0) say(2u + r() % 30u, {static_cast<uint32_t>(r())});
            if (what == 7u) g_dead = !g_dead;
            if (what == 9u) g_lose_every = r() % 2u * (20u + r() % 200u);
            if (what == 8u) g_slow_us = 50u + r() % 300u;
            go(r() % (r() % 3u == 0u ? 5000u : 60u));
        }
        g_dead = false;
        g_lose_every = 0u;
        g_slow_us = 150u;
        if (g_plugged) unplug();
        CHECK(g_port[0x1A] != 0x05u || !g_plugged);
        go(14000u); /* one that is back sooner after a reset counts as the same */
        plug({});
        go(30000u);
        CHECK(at_nine() && limit() == 2000 && g_port[0x1A] == 0x0Au);
    }
}

static void chaos(uint32_t seeds) {
    for (uint32_t seed = 1u; seed <= seeds; ++seed)
        chaos_one(seed);
}

/* All that may go to the port. */
static void what_may_be_written() {
    using malum::mt6893_i2c::Bus;
    const auto ask = [](uint32_t o) {
        const uint8_t d[5] = {0x54u, static_cast<uint8_t>(o), static_cast<uint8_t>(o >> 8),
                              static_cast<uint8_t>(o >> 16), static_cast<uint8_t>(o >> 24)};
        return malum::mt6893_i2c::write_allowed(Bus::I2c5, 0x4Eu, d, 5u);
    };
    CHECK(ask(pd::request({2u, 9000, 2000})) && ask(pd::request({1u, 5000, 3000})));
    CHECK(!ask(pd::request({2u, 9000, 2010})) && !ask(pd::request({1u, 5000, 3010})) && !ask(0u) &&
          !ask(~0u));
    uint32_t headers = 0u;
    for (uint32_t h = 0u; h < 65536u; ++h) {
        const uint8_t d[3] = {0x52u, static_cast<uint8_t>(h), static_cast<uint8_t>(h >> 8)};
        if (!malum::mt6893_i2c::write_allowed(Bus::I2c5, 0x4Eu, d, 3u)) continue;
        ++headers;
        CHECK((h & 1u << 8) == 0u && (h >> 6 & 3u) == 1u);
    }
    CHECK(headers == 4u * 2u * 8u);
    for (uint32_t v = 0u; v < 256u; ++v) {
        const uint8_t d[2] = {0x61u, static_cast<uint8_t>(v)};
        CHECK(malum::mt6893_i2c::write_allowed(Bus::I2c5, 0x34u, d, 2u) ==
              ((v & 0x60u) == 0x40u || (v & 0x60u) == 0x20u));
    }
}

int main() {
    what_may_be_written();
    good();
    lists();
    bad_supplies();
    surprises();
    few_transfers();
    swapped();
    any_moment();
    stops();
    if (const char *seed = std::getenv("SEED")) {
        chaos_one(static_cast<uint32_t>(std::atoi(seed)));
        std::puts(g_log.c_str());
    }
    const char *const seeds = std::getenv("SEEDS");
    chaos(seeds ? static_cast<uint32_t>(std::atoi(seeds)) : 250u);
    /* Without 5 V for devices on the port, whose driver then looks at nothing: the times are others. */
    g_always = "malum_usb_5v=0 ";
    surprises();
    chaos(seeds ? static_cast<uint32_t>(std::atoi(seeds)) : 60u);
    end();
    if (g_failures == 0) std::puts("ok");
    return g_failures != 0;
}
