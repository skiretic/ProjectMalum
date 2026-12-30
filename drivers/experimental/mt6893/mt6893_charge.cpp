// SPDX-License-Identifier: MIT
/* Supply and battery of the Retroid Pocket 4 Pro: how much the MT6360 charger may take from the USB-C port, and a battery that
 * macOS can show. mt6893_charge_policy.hpp decides, and has the reasons.
 *
 * Boot-args: malum_charge=1 reads and logs, and writes only against heat: the battery's current goes down while the
 * board is warm, at 57 C or without readings the input too, and both come back to what they were. If the supply is unplugged
 * while its limit is low, that follows the next one, 1.5 A and what it was before at most. With a contract for more than 5 V
 * only the battery's current goes down against heat, with 2 and 3 too. 2 lets the input go up
 * to what the supply offers, 1.5 A at most, and lowers the voltage at which the charger takes no more to Linux's 4.4 V. 3 allows 2.5 A
 * from a supply that offers 3 A, and also lets the battery take up to 1.5 A, both as Linux does, the second while the other charger is
 * known to be off. malum_charge_sim=1
 * to 6 is a made-up charger for QEMU: a good supply, a weak one, one that comes and goes, none, one that the charger
 * loses for 3 s in every 7, plugs in both ways.
 * malum_port=1 with any of them: once the supply that Linux left has gone, the port is made ready for a plug either way
 * up, and the input limit follows the new source, 1.5 A at most. With 1 the battery's current is then still only
 * lowered, against heat.
 * malum_battery=1 with any of them shows macOS a battery. Then macOS uses its settings for laptops, which sleep after a minute
 * without input: only with mt6893_awake.cpp.
 *
 * Written are the input limit and its floor, the battery's current and, with malum_port, three registers of the USB-C controller;
 * mt6893_i2c.hpp lets nothing else through. The boost converter, the voltage and the second charger are never written, and
 * nothing is while the port gives power.
 *
 * Sources of the hardware facts: mt6893_charge_policy.hpp. */

#include <stddef.h>
#include <stdint.h>

#include "malum_platform.hpp"
#include "mt6893_awake.hpp"
#include "mt6893_charge.hpp"
#include "mt6893_charge_policy.hpp"
#include "mt6893_i2c.hpp"
#include "mt6893_pd.hpp"
#include "mt6893_registry.hpp"
#include "mt6893_safety.hpp"
#include "vma2_kpi.hpp"

/* build_mt6893_kext.py, EXTRA_KPI */
extern "C" {
malum::IOService *kpi_IOPMPowerSource_powerSource();
void kpi_IOPMPowerSource_setExternalConnected(malum::IOService *, bool);
void kpi_IOPMPowerSource_setExternalChargeCapable(malum::IOService *, bool);
void kpi_IOPMPowerSource_setBatteryInstalled(malum::IOService *, bool);
void kpi_IOPMPowerSource_setIsCharging(malum::IOService *, bool);
void kpi_IOPMPowerSource_setCurrentCapacity(malum::IOService *, uint32_t);
void kpi_IOPMPowerSource_setMaxCapacity(malum::IOService *, uint32_t);
void kpi_IOPMPowerSource_setTimeRemaining(malum::IOService *, int32_t);
void kpi_IOPMPowerSource_setAmperage(malum::IOService *, int32_t);
void kpi_IOPMPowerSource_setVoltage(malum::IOService *, uint32_t);
void kpi_IOPMPowerSource_updateStatus(malum::IOService *);
}

namespace malum::mt6893_charge {
namespace {

constexpr uint32_t kEveryMs = 1000u, kLogMs = 60000u, kWaitMs = 200u, kWrongMax = 3u;
constexpr uint32_t kBatteryEveryMs = 10000u, kLinesMax = 12u;
constexpr uint32_t kRefusedMs = 60000u; /* then heat may try again */

struct Registers {
    uint8_t reg;
    uint8_t Look::*at;
};
constexpr Registers kChargerRegs[] = {{kBoostReg, &Look::boost},       {kSelectReg, &Look::select},
                                      {kInputReg, &Look::input},       {kVoltageReg, &Look::voltage},
                                      {kFloorReg, &Look::floor},       {kCurrentReg, &Look::current},
                                      {kWatchdogReg, &Look::watchdog}, {kEventsReg, &Look::events}};
constexpr Registers kPortRegs[] = {
    {kPinsReg, &Look::pins}, {kPowerReg, &Look::power}, {kListensReg, &Look::listens}};

struct State {
    uint32_t mode, sim, port;        /* boot-args */
    uint32_t asked;                  /* malum_charge itself: `mode` goes back to 1 if the charger refuses */
    uint32_t stopping;               /* atomic */
    uint32_t changed;                /* atomic: this driver has written something */
    uint8_t input, current;          /* the last that were read */
    uint8_t state;                   /* kChargeStateReg */
    uint8_t alert[2], role, control; /* kAlertReg, kRoleReg, kControlReg */
    uint8_t fake[2][256];
    IOService *battery;
} g;

uint32_t argument(const char *name, uint32_t fallback) noexcept {
    int value = 0; /* a number is stored as 32 bits, whatever the buffer */
    return kpi_PE_parse_boot_argn(name, &value, sizeof(value)) ? static_cast<uint32_t>(value) : fallback;
}

/* The made-up chip: Linux's values, and the bootloader's for the limits. */
void fake_begin() noexcept {
    uint8_t *const c = g.fake[0], *const p = g.fake[1];
    c[kSelectReg] = 0x1Bu;
    c[kInputReg] = 0x22u;
    c[kVoltageReg] = 0x5Au;
    c[kFloorReg] = 0x0Du;
    c[kCurrentReg] = 0x10u;
    c[kWatchdogReg] = 0x52u;
    c[kChargeStateReg] = 0x62u;
    p[kPinsReg] = 0x13u;
    if (g.sim != 6u) return;
    /* As Linux leaves it, with a contract on the first pin. */
    c[kInputReg] = 0x72u;
    c[kFloorReg] = 0x0Bu;
    c[kCurrentReg] = 0x38u;
    p[kListensReg] = 0x21u;
    p[kControlReg] = 0x71u;
    p[kRoleReg] = kRoleOne;
}
/* malum_charge_sim=6: from this second on a source on this CC pin, with this resistor (1: 0.5 A, 2: 1.5 A, 3: 3 A, 0: none). It
 * gives a voltage only if it finds ours. */
struct Plug {
    uint32_t at_s;
    uint8_t pin, resistor;
};
constexpr Plug kPlugs[] = {{0u, 1u, 3u},   {40u, 1u, 0u},  {50u, 2u, 2u},  {90u, 2u, 0u},  {92u, 2u, 1u},
                           {120u, 1u, 0u}, {130u, 1u, 3u}, {170u, 1u, 0u}, {180u, 2u, 3u}, {183u, 2u, 0u},
                           {184u, 1u, 1u}, {210u, 1u, 0u}, {220u, 2u, 2u}};
void fake_plugs(uint32_t now) noexcept {
    uint8_t *const c = g.fake[0], *const p = g.fake[1];
    const Plug *plug = kPlugs;
    for (const Plug &next : kPlugs)
        if (now / 1000u >= next.at_s) plug = &next;
    const uint32_t shift = plug->pin == 2u ? 2u : 0u;
    const bool found = plug->resistor != 0u && (p[kRoleReg] >> shift & 3u) == 2u;
    p[kPinsReg] = static_cast<uint8_t>(0x10u | (found ? plug->resistor << shift : 0u));
    p[kPowerReg] = found ? 0x0Du : 0x09u;
    c[kEventsReg] = found ? 0x80u : 0u;
}
void fake_step(uint32_t now) noexcept {
    if (g.sim == 6u) return fake_plugs(now);
    uint8_t *const c = g.fake[0], *const p = g.fake[1];
    const bool there = g.sim != 4u && (g.sim != 3u || now / 20000u % 2u == 0u);
    const bool sags = g.sim == 2u && input_ma(c[kInputReg]) > 1200;
    p[kPowerReg] = there ? 0x0Du : 0u;
    const bool lost = g.sim == 5u && now / 1000u % 7u >= 4u; /* 4 s good, 3 s lost */
    c[kEventsReg] = static_cast<uint8_t>((there && !lost ? 0x80u : 0u) | (there && sags ? 0x40u : 0u));
}

struct FakeSession {
    bool read(uint8_t chip, uint8_t reg, uint8_t *data, uint32_t) noexcept {
        *data = g.fake[chip == kPort ? 1u : 0u][reg];
        return true;
    }
    bool write(uint8_t chip, const uint8_t *data, uint32_t) noexcept {
        g.fake[chip == kPort ? 1u : 0u][data[0]] = data[1];
        return true;
    }
};

/* One byte at a time, over the real bus or the made-up one. */
template <class Session> class Bus {
  public:
    explicit Bus(Session &session) noexcept : session_(session) {}
    bool read(uint8_t chip, uint8_t reg, uint8_t &value) noexcept {
        return session_.read(chip, reg, &value, 1u);
    }
    /* Written, and there. */
    bool write(uint8_t reg, uint8_t value) noexcept {
        const uint8_t data[2] = {reg, value};
        if (!write_allowed(reg, value)) return false;
        __atomic_store_n(&g.changed, 1u, __ATOMIC_RELEASE);
        uint8_t back = 0u;
        return session_.write(kCharger, data, sizeof(data)) && read(kCharger, reg, back) && back == value;
    }

    bool write_port(Port::Write w) noexcept {
        const uint8_t data[2] = {w.reg, w.value};
        uint8_t back = 0u;
        return port_write_allowed(w.reg, w.value) && session_.write(kPort, data, sizeof(data)) &&
               read(kPort, w.reg, back) && back == w.value;
    }

  private:
    Session &session_;
};
/* Holds the bus while `use` runs. Failures are logged by run(), once. */
template <class Use> auto with_bus(uint32_t wait_ms, Use use) noexcept {
    if (g.sim != 0u) {
        FakeSession session;
        Bus<FakeSession> bus(session);
        return use(bus);
    }
    mt6893_i2c::Session session(mt6893_i2c::Bus::I2c5, wait_ms, true);
    Bus<mt6893_i2c::Session> bus(session);
    return use(bus);
}

template <class AnyBus> bool look_at(AnyBus &bus, Look &l) noexcept {
    for (const Registers &r : kChargerRegs)
        if (!bus.read(kCharger, r.reg, l.*r.at)) return false;
    for (const Registers &r : kPortRegs)
        if (!bus.read(kPort, r.reg, l.*r.at)) return false;
    return bus.read(kCharger, kChargeStateReg, g.state) && bus.read(kPort, kAlertReg, g.alert[0]) &&
           bus.read(kPort, kAlertReg + 1u, g.alert[1]) && bus.read(kPort, kRoleReg, g.role) &&
           bus.read(kPort, kControlReg, g.control);
}

/* Down before up, and the supply's side before the battery's. The battery's goes down even if the supply's was refused. A limit
 * that is already below the lowest one stays, except that a new supply gets that much. */
template <class AnyBus> bool apply(AnyBus &bus, const Look &l, const Decision &d) noexcept {
    bool ok = d.floor_mv == 0 || floor_mv(l.floor) == d.floor_mv ||
              bus.write(kFloorReg, with_floor(l.floor, d.floor_mv));
    const bool heat = d.why == Why::Hot || d.why == Why::Blind;
    if (d.input_ma != 0 && input_ma(l.input) != d.input_ma && !(heat && input_ma(l.input) < d.input_ma))
        ok = bus.write(kInputReg, with_input(l.input, d.input_ma)) && ok;
    if ((ok || d.current_ma < current_ma(l.current)) && d.current_ma != 0 &&
        current_ma(l.current) != d.current_ma &&
        !(d.current_ma == kLeastMa && current_ma(l.current) < kLeastMa))
        ok = bus.write(kCurrentReg, with_current(l.current, d.current_ma)) && ok;
    return ok;
}

/* Ready for the next plug, whichever way up it comes. The input limit is at its lowest before a source can find us. */
template <class AnyBus> bool open_port(AnyBus &bus, Look &l) noexcept {
    for (;;) {
        if (!look_at(bus, l)) return false;
        if (!Port::empty(l, g.role, g.control)) return true; /* somebody was faster: next time */
        if (input_ma(l.input) != kLeastMa) return false;
        const Port::Write w = Port::next(l, g.role, g.control);
        if (w.reg == 0u) return true;
        klog("[MT6893-CHARGE] port: register %x becomes %x\n", w.reg, w.value);
        if (!bus.write_port(w)) return false;
    }
}

/* What the registers had, and what they should have; in brackets the registers in the order of Look, then the charge state. */
void print(const char *what, const Look &l, const Decision &d, const mt6893_safety::Reading &r,
           uint32_t percent) noexcept {
    klog("[MT6893-CHARGE] %s: %s. input %d mA, should be %d; battery at most %d mA, should be %d; offered %d "
         "mA%s; battery "
         "%d mV %d mA, about %u %%, board %d (%x %x %x %x %x %x %x %x, %x %x %x, %x)\n",
         what, name(d.why), input_ma(l.input), d.input_ma != 0 ? d.input_ma : input_ma(l.input),
         current_ma(l.current), d.current_ma != 0 ? d.current_ma : current_ma(l.current), offered_ma(l.pins),
         l.talk == Talk::Nine     ? ", agreed 9 V"
         : l.talk == Talk::Five   ? ", agreed 5 V"
         : (l.listens & 1u) != 0u ? " or by contract"
                                  : "",
         r.mv, r.ma, percent, r.board_mc, l.boost, l.select, l.input, l.voltage, l.floor, l.current,
         l.watchdog, l.events, l.pins, l.power, l.listens, g.state);
}

/* The battery in macOS: percent, and whether a supply is there. */
void publish_battery() noexcept {
    IOService *const parent = kpi_IOService_getResourceService();
    IOService *const battery = kpi_IOPMPowerSource_powerSource();
    if (!battery) {
        klog("[MT6893-CHARGE] no battery object\n");
        return;
    }
    kpi_IOPMPowerSource_setBatteryInstalled(battery, true);
    kpi_IOPMPowerSource_setMaxCapacity(battery, 100u);
    if (!parent || !kpi_IOService_attach(battery, parent) || !kpi_IOService_start(battery, parent)) {
        klog("[MT6893-CHARGE] macOS does not take the battery\n");
        return; /* never freed: whoever looks at it may still hold it */
    }
    g.battery = battery;
}
void tell_macos(const Gauge &gauge, const Shown &shown, bool first) noexcept {
    IOService *const b = g.battery;
    if (!b) return;
    kpi_IOPMPowerSource_setExternalConnected(b, shown.supply());
    kpi_IOPMPowerSource_setExternalChargeCapable(b, shown.supply());
    kpi_IOPMPowerSource_setIsCharging(b, shown.charging());
    kpi_IOPMPowerSource_setCurrentCapacity(b, gauge.percent());
    kpi_IOPMPowerSource_setVoltage(b, static_cast<uint32_t>(gauge.mv()));
    kpi_IOPMPowerSource_setAmperage(b, shown.ma());
    kpi_IOPMPowerSource_setTimeRemaining(b, Gauge::minutes(gauge.percent(), shown.ma()));
    if (first) kpi_IOService_registerService(b, 0u);
    kpi_IOPMPowerSource_updateStatus(b);
}

void run(void *) noexcept {
    Policy policy(g.mode >= 3u);
    HeatOnly heat_only;
    bool refused = false, was_warm = false; /* refused: the charger did not keep what was written */
    uint32_t refused_at = 0u;
    Port port;
    bool ours = g.port != 0u && mt6893_safety::from_bootloader(), /* there never was a contract of Linux's */
        blinked = false; /* with malum_port: Linux's supply is gone; one short look found no voltage */
    uint32_t port_failed = 0u;
    Gauge gauge;
    Shown shown;
    uint32_t lost = 0u, lost_looks = 0u, lines = 0u; /* since the last regular line */
    bool usable = true;
    const uint64_t start = now_usec();
    uint32_t log_at = 0u, battery_at = 0u, wrong = 0u, failed = 0u;
    Why printed = Why::Hold;
    int32_t printed_ma = -1;
    bool told = false, supply_told = false, told_sink = false;
    while (__atomic_load_n(&g.stopping, __ATOMIC_ACQUIRE) == 0u) {
        const auto now = static_cast<uint32_t>((now_usec() - start) / 1000u);
        const mt6893_safety::Reading r = mt6893_safety::last_reading();
        const bool fresh = r.at_ms != 0u && r.now_ms - r.at_ms <= 3000u;
        Look l;
        l.now_ms = now;
        l.heat_ok = fresh && r.soc_ok && r.board_ok;
        l.alone = g.sim != 0u || mt6893_safety::second_charger_off();
        l.board_mc = r.board_mc;
        l.chip_mc = r.soc_mc;
        Decision d, todo;
        if (g.sim != 0u) fake_step(now);
        const bool waits = refused && now - refused_at < kRefusedMs;
        const bool wrote = with_bus(kWaitMs, [&](auto &bus) {
            l.ok = look_at(bus, l);
            const mt6893_pd::Agreed agreed = mt6893_pd::agreed(); /* changes only with the bus held */
            l.talk = agreed.talk;
            l.talk_ma = agreed.ma;
            const uint8_t pins = l.pins, power = l.power;
            if (l.ok && ours) as_sink(l, g.role);
            if (l.ok && !told_sink && (pins != l.pins || power != l.power)) {
                told_sink = true;
                klog("[MT6893-CHARGE] the port says %x %x: we are the sink\n", pins, power);
            }
            const Look real = l;
            if (blinked)
                l.power &= static_cast<uint8_t>(~(1u << 2)); /* gone and back: another one, perhaps */
            blinked = false;
            d = policy.step(l);
            if (g.port != 0u && d.why == Why::NoSupply) ours = true;
            l = real;
            /* Without readings the last ones say what else is in the registers. */
            if (l.ok) {
                g.input = l.input;
                g.current = l.current;
            } else {
                l.input = g.input;
                l.current = g.current;
            }
            if (__atomic_load_n(&g.stopping, __ATOMIC_ACQUIRE) != 0u) return true;
            todo = d;
            if (g.mode < 2u || d.why == Why::Contract) {
                todo = heat_only.of(policy.heat(), l, d, ours); /* also while it waits: the supply may go */
                if (waits) {
                    todo = {d.why, 0, 0};
                    return true;
                }
            }
            if (!apply(bus, l, todo)) return false;
            if (ours && port_failed < kWrongMax && port.gone(now, Port::empty(l, g.role, g.control)) &&
                Port::next(l, g.role, g.control).reg != 0u) {
                Look again = l;
                const bool ok = open_port(bus, again);
                port_failed = ok ? 0u : port_failed + 1u;
                if (!ok)
                    klog("[MT6893-CHARGE] THE PORT DOES NOT TAKE THAT (%u of %u)\n", port_failed, kWrongMax);
            }
            return true;
        });
        if (!l.ok) {
            if (failed++ == 0u) klog("[MT6893-CHARGE] the charger does not answer\n");
        } else if (failed != 0u) {
            klog("[MT6893-CHARGE] the charger answers again, after %u times\n", failed);
            failed = 0u;
        }
        if (!wrote && l.ok)
            ++wrong;
        else if (!waits)
            wrong = 0u;
        if (refused && !waits && l.ok && (todo.input_ma != 0 || todo.current_ma != 0)) {
            if (wrote) {
                klog("[MT6893-CHARGE] the charger keeps what is written again\n");
                refused = false;
            } else {
                refused_at = now; /* one try a minute */
            }
            wrong = 0u;
        }
        if (wrong >= kWrongMax) {
            klog("[MT6893-CHARGE] THE CHARGER DOES NOT KEEP WHAT IS WRITTEN: only reading from now on, and "
                 "one try a minute against heat\n");
            g.mode = 1u;
            g.port = 0u;
            refused = true;
            refused_at = now;
            ours = false;
            wrong = 0u;
        }
        if (policy.heat().warm() != was_warm) {
            was_warm = !was_warm;
            klog("[MT6893-CHARGE] the board is %s: %d. The battery's limit was %d mA%s\n",
                 was_warm ? "warm" : "no longer warm", l.board_mc, current_ma(l.current),
                 was_warm ? ", 500 at most now, if its settings are known" : "");
        }
        const bool there = (l.power & 1u << 2) != 0u && (l.power & 1u) != 0u && (l.boost & 1u) == 0u;
        if (l.ok && fresh && r.battery_ok && Gauge::plausible(r.mv, r.ma))
            shown.step(now, there, (l.events & 1u << 7) != 0u && g.state >> 6 == 2u, r.ma);
        const uint32_t percent = fresh && r.battery_ok
                                     ? gauge.step(now, r.mv, r.ma, r.charge_uah, shown.supply(), shown.full())
                                     : gauge.percent();
        const bool regular = now >= log_at;
        const bool news =
            (d.why != printed && d.why != Why::Hold) || ((g.mode >= 2u || ours) && d.input_ma != printed_ma);
        if (l.ok && (regular || (news && lines < kLinesMax))) {
            print(regular ? "state" : "change", l, todo, r, percent);
            ++lines;
            printed = d.why;
            printed_ma = d.input_ma;
        }
        if (l.ok && regular) {
            klog("[MT6893-CHARGE] with its voltage there the charger lost the supply %u times, %u of 240 "
                 "looks; macOS "
                 "sees %s, %s, %d mA; alert %x %x, resistors %x\n",
                 lost, lost_looks, shown.supply() ? "a supply" : "no supply",
                 shown.full()       ? "full"
                 : shown.charging() ? "charging"
                                    : "not charging",
                 shown.ma(), g.alert[0], g.alert[1], g.role);
            log_at = now + kLogMs;
            lost = lost_looks = lines = 0u;
        }
        if (g.battery && gauge.known() && l.ok && (now >= battery_at || shown.supply() != supply_told)) {
            tell_macos(gauge, shown, !told);
            told = true;
            supply_told = shown.supply();
            battery_at = now + kBatteryEveryMs;
        }
        /* Four short looks for the log: what comes and goes within a second. */
        for (uint32_t i = 0u; i < 4u && __atomic_load_n(&g.stopping, __ATOMIC_ACQUIRE) == 0u; ++i) {
            uint8_t events = 0u, power = 0u;
            if (l.ok && there && with_bus(kWaitMs, [&](auto &bus) {
                    return bus.read(kCharger, kEventsReg, events) && bus.read(kPort, kPowerReg, power);
                })) {
                if ((power & 1u << 2) == 0u) blinked = true;
                const bool good = (events & 1u << 7) != 0u;
                if (!good && usable) ++lost;
                if (!good) ++lost_looks;
                usable = good;
            }
            kpi_IOSleep(kEveryMs / 4u);
        }
    }
}

} // namespace

bool quiesce(uint32_t wait_ms) noexcept {
    if (__atomic_exchange_n(&g.stopping, 1u, __ATOMIC_ACQ_REL) != 0u) return true;
    if (__atomic_load_n(&g.changed, __ATOMIC_ACQUIRE) == 0u) return true;
    return with_bus(wait_ms, [](auto &bus) {
        uint8_t boost = 0u, input = 0u, floor = 0u, current = 0u;
        if (!bus.read(kCharger, kBoostReg, boost) || !bus.read(kCharger, kInputReg, input) ||
            !bus.read(kCharger, kFloorReg, floor) || !bus.read(kCharger, kCurrentReg, current))
            return false;
        if ((boost & 1u) != 0u) return true;
        const bool stays = by_contract(floor) && !mt6893_pd::enabled();
        const bool less =
            stays || input_ma(input) <= kLeastMa || bus.write(kInputReg, with_input(input, kLeastMa));
        const bool ok = (g.asked < 2u || current_ma(current) <= kLeastMa ||
                         bus.write(kCurrentReg, with_current(current, kLeastMa))) &&
                        less;
        klog("[MT6893-CHARGE] %s %d mA: %s\n", stays ? "the input stays at" : "back at",
             stays ? input_ma(input) : kLeastMa, ok ? "ok" : "NOT CONFIRMED");
        return ok;
    });
}

void start() noexcept {
    g.mode = g.asked = argument("malum_charge", 0u);
    g.sim = argument("malum_charge_sim", 0u);
    g.port = argument("malum_port", 0u) == 1u ? 1u : 0u;
    if (g.mode == 0u || g.mode > 3u) return;
    if (g.sim != 0u) fake_begin();
    klog("[MT6893-CHARGE] %s%s%s\n",
         g.mode == 1u   ? "only reading, and less for the battery when the board is warm"
         : g.mode == 2u ? "the input follows the supply"
                        : "the input follows the supply, 2500 mA at most, the battery may take more",
         g.port != 0u ? "; after Linux's supply the port and the input limit are ours" : "",
         g.sim != 0u ? ", SIMULATED" : "");
    if (argument("malum_battery", 0u) == 1u && mt6893_awake::hold()) publish_battery();
    if (!kpi_IOCreateThread(run, nullptr)) klog("[MT6893-CHARGE] no thread\n");
}

} // namespace malum::mt6893_charge
