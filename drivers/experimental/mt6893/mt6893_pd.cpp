// SPDX-License-Identifier: MIT
/* 9 V from the USB-C port of the Retroid Pocket 4 Pro, by USB Power Delivery. mt6893_pd_proto.hpp decides, and has the reasons.
 *
 * 5 V at 2.5 A lose too much on the way through a dock and its cable; 9 V at 2 A do not. The boot-arg malum_pd=1 switches this on,
 * only together with malum_charge=3. Without it nothing here runs, and the port does not acknowledge any message.
 *
 * The port controller sends the acknowledgments by itself, and has to be asked for messages: a source waits 24 ms for a request, and
 * the thread looks every 3 ms while it waits for something, else every 10. While a contract holds and all is well, most of these
 * looks are only for messages: each of the six transfers of a whole look keeps a core busy for about 32 us.
 *
 * If all of macOS stops, the 9 V stay, as the source hears nothing else. The charger goes on by itself within its own
 * limits: 2 A from the supply, 7.8 V as its floor, 1.5 A and 4.35 V for the battery.
 *
 * Sources of the hardware facts: mt6893_pd_proto.hpp. */

#include <stdint.h>

#include "malum_platform.hpp"
#include "mt6893_i2c.hpp"
#include "mt6893_pd.hpp"
#include "mt6893_pd_proto.hpp"
#include "mt6893_safety.hpp"
#include "vma2_kpi.hpp"

namespace malum::mt6893_pd {
namespace {

namespace charge = mt6893_charge;
using charge::kCharger;
using charge::kPort;
using Bus = mt6893_i2c::Session;

constexpr uint32_t kMostLines = 200u, kStopStepMs = 3u;
constexpr uint32_t kWholeLookMs = 50u; /* a pulled plug takes this and two looks more */

uint32_t g_enabled, g_stopping;  /* atomic */
uint32_t g_talk, g_ma, g_active; /* atomic, written only with the bus held */
/* The rest only with the bus held. */
constinit Sink g_sink;
uint8_t g_too_much;
bool g_owed;               /* an end that did not arrive at the chips */
bool g_prepared, g_eleven; /* the chips are set up for this; the charger's input stands 9 V */
uint32_t g_lines;
bool g_calm;         /* at the last whole look a contract held, and nothing was to be done */
uint32_t g_whole_ms; /* when that was */

uint32_t now_ms() noexcept {
    return static_cast<uint32_t>(now_usec() / 1000u);
}
bool read(Bus &bus, uint8_t chip, uint8_t reg, uint8_t &value) noexcept {
    return bus.read(chip, reg, &value, 1u);
}
bool write(Bus &bus, uint8_t chip, uint8_t reg, uint8_t value) noexcept {
    const uint8_t data[2] = {reg, value};
    return bus.write(chip, data, sizeof(data));
}
/* Written if it is not there already, and there. */
bool set(Bus &bus, uint8_t chip, uint8_t reg, uint8_t value) noexcept {
    uint8_t back = 0u;
    bool sent = false, read_back = read(bus, chip, reg, back);
    for (uint32_t i = 0u; i < 3u; ++i) {
        if (read_back && back == value) return true;
        sent = write(bus, chip, reg, value);
        read_back = read(bus, chip, reg, back);
    }
    if (read_back && back == value) return true;
    if (g_lines++ < kMostLines)
        klog("[MT6893-PD] register %x of %x: %x wanted, %x there (sent %u, read %u)\n", reg, chip, value,
             back, sent, read_back);
    return false;
}

void publish() noexcept {
    __atomic_store_n(&g_ma, static_cast<uint32_t>(g_sink.ma()), __ATOMIC_RELEASE);
    __atomic_store_n(&g_talk, static_cast<uint32_t>(g_sink.talk()), __ATOMIC_RELEASE);
    __atomic_store_n(&g_active, g_sink.active() ? 1u : 0u, __ATOMIC_RELEASE);
}

bool set_floor(Bus &bus, int32_t mv) noexcept {
    return set(bus, kCharger, charge::kFloorReg, charge::with_floor(1u, mv));
}
/* The current before the floor: at 9 V nothing else would hold it back. */
bool low(Bus &bus) noexcept {
    uint8_t input = 0u;
    if (!read(bus, kCharger, charge::kInputReg, input)) return false;
    const bool less = charge::input_ma(input) <= charge::kLeastMa ||
                      set(bus, kCharger, charge::kInputReg, charge::with_input(input, charge::kLeastMa));
    return set_floor(bus, charge::kFloorMv) && less;
}
bool prepare(Bus &bus, uint32_t pin) noexcept {
    uint8_t value = 0u;
    if (!g_prepared) {
        if (!read(bus, kCharger, kTooMuchReg, g_too_much)) return false;
        for (const Setting &s : kReceiver) {
            if (!read(bus, kPort, s.reg, value)) return false;
            if (value != s.value && g_lines++ < kMostLines)
                klog("[MT6893-PD] receiver %x was %x\n", s.reg, value);
        }
        g_prepared = true;
    }
    g_eleven =
        set(bus, kCharger, kTooMuchReg, static_cast<uint8_t>((g_too_much & ~kTooMuchMask) | kTooMuch11V));
    bool ok = g_eleven && set(bus, kPort, kFaultControlReg, kFaultsOff) &&
              set(bus, kPort, kPlugReg, pin == 2u ? 1u : 0u);
    for (const Setting &s : kReceiver)
        ok = ok && (s.stays ? set(bus, kPort, s.reg, s.value) : write(bus, kPort, s.reg, s.value));
    const uint8_t clear[3] = {kAlertReg, kAlerts & 0xFFu, kAlerts >> 8};
    return ok && bus.write(kPort, clear, sizeof(clear));
}
/* The port deaf again, and both chips as they were. Only with 5 V or nothing on the port. */
bool put_back(Bus &bus) noexcept {
    bool ok = set(bus, kPort, kListenReg, 0u);
    if (!g_prepared) return ok;
    ok = set(bus, kPort, kFaultControlReg, kFaultsOn) && ok;
    if ((g_too_much & kTooMuchMask) == kTooMuch6V5) ok = set(bus, kCharger, kTooMuchReg, g_too_much) && ok;
    if (ok) g_prepared = g_eleven = false;
    return ok;
}
bool send(Bus &bus, const Message &m) noexcept {
    const uint32_t n = count(m.header);
    const uint8_t header[3] = {kSendHeaderReg, static_cast<uint8_t>(m.header),
                               static_cast<uint8_t>(m.header >> 8)};
    uint8_t objects[1u + 8u] = {kSendObjectsReg};
    for (uint32_t i = 0u; i < 4u * n && i < 8u; ++i)
        objects[1u + i] = static_cast<uint8_t>(m.object[i / 4u] >> 8u * (i % 4u));
    return write(bus, kPort, kSendCountReg, static_cast<uint8_t>(2u + 4u * n)) &&
           bus.write(kPort, header, sizeof(header)) && (n == 0u || bus.write(kPort, objects, 1u + 4u * n)) &&
           write(bus, kPort, kTransmitReg, kSendMessage);
}
bool receive(Bus &bus, Look &l) noexcept {
    uint8_t head[4] = {}, objects[28] = {}; /* bytes, kind, header */
    if (!bus.read(kPort, kReceivedReg, head, sizeof(head))) return false;
    l.received.header = static_cast<uint16_t>(head[2] | head[3] << 8);
    const uint32_t bytes = 4u * count(l.received.header);
    for (uint32_t at = 0u; at < bytes; at += 14u)
        if (!bus.read(kPort, static_cast<uint8_t>(kObjectsReg + at), objects + at,
                      bytes - at < 14u ? bytes - at : 14u))
            return false;
    for (uint32_t i = 0u; i < bytes; ++i)
        l.received.object[i / 4u] |= static_cast<uint32_t>(objects[i]) << 8u * (i % 4u);
    /* The count has the header, and the byte before it or not. Kind 0: from the port itself, not from the cable. No message of
     * revision 2.0 has bit 15. */
    l.message = (head[0] == bytes + 2u || head[0] == bytes + 3u) && (head[1] & 7u) == 0u &&
                (l.received.header & 0x8000u) == 0u;
    return true;
}
void look_at(Bus &bus, Look &l) noexcept {
    uint8_t alerts[2] = {}, power = 0u, pins = 0u, role = 0u, boost = 0u, events = 0u;
    l.ok = bus.read(kPort, kAlertReg, alerts, sizeof(alerts)) && read(bus, kPort, charge::kPowerReg, power) &&
           read(bus, kPort, charge::kPinsReg, pins) && read(bus, kPort, charge::kRoleReg, role) &&
           read(bus, kCharger, charge::kBoostReg, boost) &&
           (!g_sink.wants_held() || read(bus, kCharger, charge::kEventsReg, events));
    if (!l.ok) return;
    l.voltage = (power & 1u << 2) != 0u;
    const uint32_t one = pins & 3u, two = pins >> 2 & 3u;
    l.pin = one != 0u && two == 0u ? 1u : two != 0u && one == 0u ? 2u : 0u;
    l.ours = (role == charge::kRoleBoth || role == charge::kRoleOne || role == charge::kRoleTwo ||
              role == g_sink.pins()) &&
             (boost & 1u) == 0u && (power & 1u << 4) == 0u;
    l.held = (events & 0xC0u) == 0x80u;
    l.alerts = static_cast<uint16_t>((alerts[0] | alerts[1] << 8) & kAlerts);
    if (!g_sink.active() || l.alerts == 0u) return;
    if ((l.alerts & kReceived) != 0u && !receive(bus, l)) {
        l.ok = false; /* again, with everything still there */
        return;
    }
    /* Only what was seen: the next message comes into the chip after this. */
    const uint8_t clear[3] = {kAlertReg, static_cast<uint8_t>(l.alerts), static_cast<uint8_t>(l.alerts >> 8)};
    if (!bus.write(kPort, clear, sizeof(clear))) l.ok = false;
}
bool act(Bus &bus, const Look &l, const Step &s) noexcept {
    bool ok = !s.low || low(bus);
    if (s.end) ok = put_back(bus) && ok;
    if (s.begin) ok = ok && prepare(bus, l.pin);
    if (s.roles) ok = ok && set(bus, kPort, kHeaderReg, g_sink.host() ? kAsHost : kAsDevice);
    if (s.begin) ok = ok && set(bus, kPort, kListenReg, kListen);
    if (s.raise) ok = ok && g_eleven && set_floor(bus, charge::kNineFloorMv);
    if (s.pins != 0u) ok = set(bus, kPort, charge::kRoleReg, s.pins) && ok;
    /* A request only once the charger takes no more than 500 mA. */
    if (s.send == Send::Message) ok = ok && send(bus, s.message);
    if (s.send == Send::Reset) ok = write(bus, kPort, kTransmitReg, kSendReset) && ok;
    return ok;
}
void say(uint32_t now, const Look &l, const Step &s, bool ok) noexcept {
    if ((!s.news && ok) || g_lines >= kMostLines) return;
    ++g_lines;
    klog("[MT6893-PD] t=%u ms: %s%s (%d mA, alerts %x, header %x, pin %u)\n", now, s.news ? s.news : "",
         ok ? "" : " NOT WRITTEN", g_sink.ma(), l.alerts, l.received.header, l.pin);
}
/* Nothing but the messages has to be looked at. An answer that did not come counts as one that needs the whole look. */
bool only_messages(Bus &bus, uint32_t now) noexcept {
    if (!g_calm || now - g_whole_ms >= kWholeLookMs) return false;
    uint8_t alerts[2] = {};
    return bus.read(kPort, kAlertReg, alerts, sizeof(alerts)) &&
           ((alerts[0] | alerts[1] << 8) & kAlerts) == 0;
}
bool calm(const Look &l, const Step &s) noexcept {
    const charge::Talk talk = g_sink.talk();
    return l.ok && l.voltage && l.pin != 0u && l.ours && l.alerts == 0u && s.send == Send::Nothing &&
           !g_owed && (talk == charge::Talk::Five || (talk == charge::Talk::Nine && l.held));
}
/* One look and what follows from it. `down`: only 5 V from now on. */
uint32_t turn(Bus &bus, bool down) noexcept {
    Look l;
    l.now_ms = now_ms();
    if (!down && only_messages(bus, l.now_ms)) return 10u;
    look_at(bus, l);
    Step s = g_sink.step(l);
    if (g_owed && l.ok && l.ours && !g_sink.active())
        g_owed = !(low(bus) && put_back(bus) && set(bus, kPort, charge::kRoleReg, charge::kRoleBoth));
    if (down && l.ok && s.send == Send::Nothing) {
        const Step more = g_sink.go_down(l.now_ms);
        if (more.send != Send::Nothing) s = more;
    }
    const bool ok = act(bus, l, s); /* before any line: a source does not wait for the console */
    if (s.end && !ok) g_owed = true;
    if (l.message && count(l.received.header) != 0u && type(l.received.header) == SourceCap &&
        g_lines < kMostLines) {
        ++g_lines;
        const uint32_t *const o = l.received.object;
        klog("[MT6893-PD] it has %u: %x %x %x %x %x %x %x\n", count(l.received.header), o[0], o[1], o[2],
             o[3], o[4], o[5], o[6]);
    }
    say(l.now_ms, l, s, ok);
    if (!ok && l.ok) {
        const Step last = g_sink.refused(l.now_ms);
        const bool sent = act(bus, l, last);
        if (last.end && !sent) g_owed = true;
        say(l.now_ms, l, last, sent);
    }
    g_calm = ok && calm(l, s);
    g_whole_ms = l.now_ms;
    publish();
    return s.next_ms;
}

/* Every minute: the log's first minute is soon overwritten. */
void tell(uint32_t now) noexcept {
    static uint32_t last;
    if (now - last < 60000u) return;
    last = now;
    const charge::Talk talk = g_sink.talk();
    klog("[MT6893-PD] now: %s, %d mA\n",
         talk == charge::Talk::Nine   ? "9 V"
         : talk == charge::Talk::Five ? "5 V by contract"
         : talk == charge::Talk::Busy ? "talking"
                                      : "no contract",
         g_sink.ma());
}

void run(void *) noexcept {
    for (;;) {
        uint32_t next = 10u;
        {
            Bus bus(mt6893_i2c::Bus::I2c5, 200u, true);
            if (__atomic_load_n(&g_stopping, __ATOMIC_ACQUIRE) != 0u) return;
            if (bus.ready()) next = turn(bus, false);
        }
        tell(now_ms());
        kpi_IOSleep(next);
    }
}

} // namespace

bool enabled() noexcept {
    return __atomic_load_n(&g_enabled, __ATOMIC_ACQUIRE) != 0u;
}
Agreed agreed() noexcept {
    return {static_cast<charge::Talk>(__atomic_load_n(&g_talk, __ATOMIC_ACQUIRE)),
            static_cast<int32_t>(__atomic_load_n(&g_ma, __ATOMIC_ACQUIRE))};
}
bool active() noexcept {
    return __atomic_load_n(&g_active, __ATOMIC_ACQUIRE) != 0u;
}

bool quiesce(uint32_t wait_ms) noexcept {
    if (!enabled() || __atomic_exchange_n(&g_stopping, 1u, __ATOMIC_ACQ_REL) != 0u) return true;
    const uint32_t start = now_ms();
    bool down = false, forced = false;
    while (!down && now_ms() - start < wait_ms) {
        {
            Bus bus(mt6893_i2c::Bus::I2c5, 200u, true);
            if (bus.ready()) {
                (void)turn(bus, true);
                down = g_sink.is_down();
                /* No answer in half of the time: without asking. */
                if (!down && !forced && now_ms() - start >= wait_ms / 2u) {
                    forced = true;
                    (void)act(bus, {}, g_sink.give_up(now_ms()));
                }
                if (down)
                    down = low(bus) && put_back(bus) && set(bus, kPort, charge::kRoleReg, charge::kRoleBoth);
                /* The charger's thread leaves the limits alone from now on. */
                __atomic_store_n(&g_talk, static_cast<uint32_t>(charge::Talk::Busy), __ATOMIC_RELEASE);
            }
        }
        if (!down) kpi_IOSleep(kStopStepMs);
    }
    klog("[MT6893-PD] back to 5 V%s: %s, %u ms\n", forced ? " by opened pins" : "",
         down ? "ok" : "NOT CONFIRMED", now_ms() - start);
    return down;
}

void back_to_five(uint32_t wait_ms) noexcept {
    if (!enabled() || __atomic_exchange_n(&g_stopping, 1u, __ATOMIC_ACQ_REL) != 0u) return;
    Bus bus(mt6893_i2c::Bus::I2c5, wait_ms, true);
    if (!bus.ready() || !g_sink.active()) return;
    (void)low(bus);
    (void)write(bus, kPort, charge::kRoleReg, kPinsOpen); /* for the supply that is an unplugged cable */
}

void start() noexcept {
    int value = 0, mode = 0, simulated = 0;
    if (!kpi_PE_parse_boot_argn("malum_pd", &value, sizeof(value)) || value != 1) return;
    (void)kpi_PE_parse_boot_argn("malum_charge", &mode, sizeof(mode));
    (void)kpi_PE_parse_boot_argn("malum_charge_sim", &simulated, sizeof(simulated));
    if (mode != 3 || simulated != 0) {
        klog("[MT6893-PD] off: only with malum_charge=3, and not with a made-up charger\n");
        return;
    }
    const bool ours = mt6893_safety::from_bootloader();
    g_sink.begin(ours);
    klog("[MT6893-PD] 9 V, 2 A at most, from a supply that has them%s\n",
         ours ? "" : "; Linux's has to be unplugged first");
    __atomic_store_n(&g_enabled, 1u, __ATOMIC_RELEASE);
    if (!kpi_IOCreateThread(run, nullptr)) {
        __atomic_store_n(&g_enabled, 0u, __ATOMIC_RELEASE);
        klog("[MT6893-PD] no thread\n");
    }
}

} // namespace malum::mt6893_pd
