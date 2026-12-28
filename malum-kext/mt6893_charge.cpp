/* Supply and battery of the Retroid Pocket 4 Pro: how much the MT6360 charger may take from the USB-C port, and a battery that
 * macOS can show. mt6893_charge_policy.hpp decides, and has the reasons.
 *
 * Boot-args: malum_charge=1 only reads and logs. 2 lets the input go up to what the supply offers, 2.5 A at most. 3 also lets the
 * battery take up to 1.5 A, as Linux does. malum_charge_sim=1 to 5 is a made-up charger for QEMU: a good supply, a weak one,
 * one that comes and goes, none, one that the charger loses for 3 s in every 7.
 * malum_battery=1 with any of them shows macOS a battery. Then macOS uses its settings for laptops, which sleep after a minute
 * without input: only with mt6893_awake.cpp.
 *
 * Written are two registers, the input limit and the battery's current, and mt6893_i2c.hpp lets nothing else through. The
 * boost converter, the voltage, the second charger and the USB-C controller are never written. */

#include <stddef.h>
#include <stdint.h>

#include "malum_platform.hpp"
#include "mt6893_awake.hpp"
#include "mt6893_charge.hpp"
#include "mt6893_charge_policy.hpp"
#include "mt6893_i2c.hpp"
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
    uint32_t mode, sim;
    uint32_t stopping;      /* atomic */
    uint32_t changed;       /* atomic: this driver has written something */
    uint8_t input, current; /* the last that were read */
    uint8_t state;          /* kChargeStateReg */
    uint8_t alert[2], role; /* kAlertReg, kRoleReg */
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
}
void fake_step(uint32_t now) noexcept {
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
    bool write(uint8_t, const uint8_t *data, uint32_t) noexcept {
        g.fake[0][data[0]] = data[1];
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
           bus.read(kPort, kAlertReg + 1u, g.alert[1]) && bus.read(kPort, kRoleReg, g.role);
}

/* Down before up, and the supply's side before the battery's. */
template <class AnyBus> bool apply(AnyBus &bus, const Look &l, const Decision &d) noexcept {
    bool ok = true;
    if (d.input_ma != 0 && input_ma(l.input) != d.input_ma)
        ok = bus.write(kInputReg, with_input(l.input, d.input_ma));
    if (ok && d.current_ma != 0 && current_ma(l.current) != d.current_ma)
        ok = bus.write(kCurrentReg, with_current(l.current, d.current_ma));
    return ok;
}

/* What the registers had, and what they should have; in brackets the registers in the order of Look, then the charge state. */
void print(const char *what, const Look &l, const Decision &d, const mt6893_safety::Reading &r,
           uint32_t percent) noexcept {
    klog("[MT6893-CHARGE] %s: %s. input %d mA, should be %d; battery at most %d mA, should be %d; offered %d "
         "mA%s; battery "
         "%d mV %d mA, about %u %%, board %d (%x %x %x %x %x %x %x %x, %x %x %x, %x)\n",
         what, name(d.why), input_ma(l.input), d.input_ma != 0 ? d.input_ma : input_ma(l.input),
         current_ma(l.current), d.current_ma != 0 ? d.current_ma : current_ma(l.current), offered_ma(l.pins),
         (l.listens & 1u) != 0u ? " or by contract" : "", r.mv, r.ma, percent, r.board_mc, l.boost, l.select,
         l.input, l.voltage, l.floor, l.current, l.watchdog, l.events, l.pins, l.power, l.listens, g.state);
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
    Gauge gauge;
    Shown shown;
    uint32_t lost = 0u, lost_looks = 0u, lines = 0u; /* since the last regular line */
    bool usable = true;
    const uint64_t start = now_usec();
    uint32_t log_at = 0u, battery_at = 0u, wrong = 0u, failed = 0u;
    Why printed = Why::Hold;
    int32_t printed_ma = -1;
    bool told = false, supply_told = false;
    while (__atomic_load_n(&g.stopping, __ATOMIC_ACQUIRE) == 0u) {
        const auto now = static_cast<uint32_t>((now_usec() - start) / 1000u);
        const mt6893_safety::Reading r = mt6893_safety::last_reading();
        const bool fresh = r.at_ms != 0u && r.now_ms - r.at_ms <= 3000u;
        Look l;
        l.now_ms = now;
        l.heat_ok = fresh && r.soc_ok && r.board_ok;
        l.board_mc = r.board_mc;
        l.chip_mc = r.soc_mc;
        Decision d;
        if (g.sim != 0u) fake_step(now);
        const bool wrote = with_bus(kWaitMs, [&](auto &bus) {
            l.ok = look_at(bus, l);
            d = policy.step(l);
            /* Without readings the last ones say what else is in the registers. */
            if (l.ok) {
                g.input = l.input;
                g.current = l.current;
            } else {
                l.input = g.input;
                l.current = g.current;
            }
            return g.mode < 2u || __atomic_load_n(&g.stopping, __ATOMIC_ACQUIRE) != 0u || apply(bus, l, d);
        });
        if (!l.ok) {
            if (failed++ == 0u) klog("[MT6893-CHARGE] the charger does not answer\n");
        } else if (failed != 0u) {
            klog("[MT6893-CHARGE] the charger answers again, after %u times\n", failed);
            failed = 0u;
        }
        wrong = wrote || !l.ok ? 0u : wrong + 1u;
        if (wrong >= kWrongMax) {
            klog("[MT6893-CHARGE] THE CHARGER DOES NOT KEEP WHAT IS WRITTEN: only reading from now on\n");
            g.mode = 1u;
            wrong = 0u;
        }
        const bool there = (l.power & 1u << 2) != 0u && (l.power & 1u) != 0u && (l.boost & 1u) == 0u;
        if (l.ok && fresh && r.battery_ok && Gauge::plausible(r.mv, r.ma))
            shown.step(now, there, (l.events & 1u << 7) != 0u && g.state >> 6 == 2u, r.ma);
        const uint32_t percent = fresh && r.battery_ok
                                     ? gauge.step(now, r.mv, r.ma, r.charge_uah, shown.supply(), shown.full())
                                     : gauge.percent();
        const bool regular = now >= log_at;
        const bool news =
            (d.why != printed && d.why != Why::Hold) || (g.mode >= 2u && d.input_ma != printed_ma);
        if (l.ok && (regular || (news && lines < kLinesMax))) {
            print(regular ? "state" : "change", l, d, r, percent);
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
            uint8_t events = 0u;
            if (l.ok && there &&
                with_bus(kWaitMs, [&](auto &bus) { return bus.read(kCharger, kEventsReg, events); })) {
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
        uint8_t boost = 0u, input = 0u, current = 0u;
        if (!bus.read(kCharger, kBoostReg, boost) || !bus.read(kCharger, kInputReg, input) ||
            !bus.read(kCharger, kCurrentReg, current))
            return false;
        if ((boost & 1u) != 0u) return true;
        const bool ok = bus.write(kInputReg, with_input(input, kLeastMa)) &&
                        bus.write(kCurrentReg, with_current(current, kLeastMa));
        klog("[MT6893-CHARGE] back at %d mA: %s\n", kLeastMa, ok ? "ok" : "NOT CONFIRMED");
        return ok;
    });
}

void start() noexcept {
    g.mode = argument("malum_charge", 0u);
    g.sim = argument("malum_charge_sim", 0u);
    if (g.mode == 0u || g.mode > 3u) return;
    if (g.sim != 0u) fake_begin();
    klog("[MT6893-CHARGE] %s%s\n",
         g.mode == 1u   ? "only reading"
         : g.mode == 2u ? "the input follows the supply"
                        : "the input follows the supply, the battery may take more",
         g.sim != 0u ? ", SIMULATED" : "");
    if (argument("malum_battery", 0u) == 1u && mt6893_awake::hold()) publish_battery();
    if (!kpi_IOCreateThread(run, nullptr)) klog("[MT6893-CHARGE] no thread\n");
}

} // namespace malum::mt6893_charge
