// SPDX-License-Identifier: MIT
/* 5 V out of the USB-C port of the Retroid Pocket 4 Pro, from the MT6360's boost converter, for a USB device without a supply of
 * its own. mt6893_port_power.hpp decides, and has the reasons.
 *
 * After a start without Linux it is on; after Linux it does nothing, as Linux's own choice stays. malum_usb_5v=1 has it on after
 * Linux too, malum_usb_5v=0 never; malum_no_linux=1 does not switch it on. 5 V that somebody else has switched on are left alone.
 *
 * They go off at every stop, also at an emergency one. If this driver's thread hangs, the safety layer's thread switches them off; if
 * all of macOS does, only the charger's own watchdog is left, and nobody has tried that one.
 *
 * Sources of the hardware facts: mt6893_port_power.hpp. */

#include <stdint.h>

#include "malum_platform.hpp"
#include "mt6893_charge_policy.hpp"
#include "mt6893_i2c.hpp"
#include "mt6893_pd.hpp"
#include "mt6893_port_power.hpp"
#include "mt6893_safety.hpp"
#include "vma2_kpi.hpp"

namespace malum::mt6893_port_power {
namespace {

using mt6893_charge::kCharger;
using mt6893_charge::kPort;
using Bus = mt6893_i2c::Session;

constexpr int32_t kLeastMv = 3600, kStopMv = 3500; /* the safety layer stops the device at 3450 */
constexpr uint32_t kReadingMs = 3000u;             /* an older one says nothing */
constexpr uint32_t kMostLines = 40u, kTries = 3u;

uint32_t g_started, g_stopping; /* atomic */
/* Atomic, changed only with the bus held: the 5 V are ours, or may be; the port shows a source's resistor, or may. */
uint32_t g_ours, g_asking;
uint64_t g_alive_us; /* atomic: the thread's last look */

void set(uint32_t &flag, bool on) noexcept {
    __atomic_store_n(&flag, on ? 1u : 0u, __ATOMIC_RELEASE);
}
bool is(const uint32_t &flag) noexcept {
    return __atomic_load_n(&flag, __ATOMIC_ACQUIRE) != 0u;
}

bool write(Bus &bus, uint8_t chip, uint8_t reg, uint8_t value) noexcept {
    const uint8_t data[2] = {reg, value};
    uint8_t back = 0u;
    return bus.write(chip, data, sizeof(data)) && bus.read(chip, reg, &back, 1u) && back == value;
}

void look_at(Bus &bus, Look &l) noexcept {
    struct Register {
        uint8_t chip, reg;
        uint8_t Look::*to;
    };
    /* The voltage last: nothing comes between it and the switch. */
    constexpr Register kRegisters[] = {{kCharger, kBoostVoltsReg, &Look::volts},
                                       {kCharger, kBoostLimitReg, &Look::limit},
                                       {kCharger, mt6893_charge::kWatchdogReg, &Look::watchdog},
                                       {kPort, kRoleReg, &Look::role},
                                       {kPort, mt6893_charge::kControlReg, &Look::control},
                                       {kPort, kFaultReg, &Look::fault},
                                       {kPort, mt6893_charge::kListensReg, &Look::listens},
                                       {kPort, mt6893_charge::kPinsReg, &Look::pins},
                                       {kCharger, kBoostReg, &Look::boost},
                                       {kCharger, mt6893_charge::kEventsReg, &Look::events},
                                       {kPort, mt6893_charge::kPowerReg, &Look::power}};
    l.ok = bus.ready();
    l.talks = mt6893_pd::active(); /* changes only with the bus held */
    for (const Register &r : kRegisters)
        l.ok = l.ok && bus.read(r.chip, r.reg, &(l.*r.to), 1u);
}

bool show(Bus &bus, mt6893_charge::Port::Write w) noexcept {
    if (w.reg == kRoleReg && w.value == kRoleSource) set(g_asking, true);
    if (!write(bus, kPort, w.reg, w.value)) return false;
    if (w.reg == kRoleReg && w.value == kRoleBoth) set(g_asking, false);
    return true;
}
/* The watchdog first, and the voltage once more after everything else. */
bool switch_on(Bus &bus, const Look &l) noexcept {
    set(g_ours, true);
    const auto least = static_cast<uint8_t>(l.limit & ~kBoostLimitMask);
    if (least != l.limit && !write(bus, kCharger, kBoostLimitReg, least)) return false;
    if (!write(bus, kCharger, kWatchdogReg, kWatchdogOn)) return false;
    Look again;
    look_at(bus, again);
    return again.ok && !powered(again) && !again.talks && write(bus, kCharger, kBoostReg, 1u);
}
bool switch_off(Bus &bus) noexcept {
    if (!write(bus, kCharger, kBoostReg, 0u) || !write(bus, kCharger, kWatchdogReg, kWatchdogOff))
        return false;
    set(g_ours, false);
    return true;
}
/* False: not written, or not kept. */
bool act(Bus &bus, const Look &l, const Step &s) noexcept {
    bool ok = true;
    if (s.boost == Boost::On) ok = switch_on(bus, l);
    if (s.boost == Boost::Off) ok = switch_off(bus);
    if (s.kick) ok = write(bus, kCharger, kWatchdogReg, kWatchdogOn);
    if (s.port.reg != 0u) ok = show(bus, s.port) && ok;
    return ok;
}

void run(void *) noexcept {
    Source source;
    const uint64_t start = now_usec();
    uint32_t lines = 0u;
    bool battery = false;
    while (!source.given_up()) {
        const mt6893_safety::Reading r = mt6893_safety::last_reading();
        battery = r.battery_ok && r.at_ms != 0u && r.now_ms - r.at_ms <= kReadingMs &&
                  r.mv >= (battery ? kStopMv : kLeastMv);
        Look l;
        l.battery = battery;
        l.now_ms = static_cast<uint32_t>((now_usec() - start) / 1000u);
        Step s;
        bool ok = true;
        {
            Bus bus(mt6893_i2c::Bus::I2c5, 200u, true);
            if (is(g_stopping)) return;
            look_at(bus, l);
            s = source.step(l);
            ok = act(bus, l, s);
        }
        __atomic_store_n(&g_alive_us, now_usec(), __ATOMIC_RELEASE);
        if (!ok && l.ok) source.refused();
        if ((s.news || (!ok && l.ok)) && lines < kMostLines) {
            ++lines;
            klog(
                "[MT6893-5V] t=%u ms: %s%s (charger 11=%x 15=%x 1a=%x 1d=%x e0=%x, port %x %x %x %x %x %x)\n",
                l.now_ms, s.news ? s.news : "", ok ? "" : " NOT WRITTEN", l.boost, l.volts, l.limit,
                l.watchdog, l.events, l.role, l.control, l.pins, l.power, l.fault, l.listens);
        }
        kpi_IOSleep(s.next_ms);
    }
}

/* Only from the bootloader's own two values, in Linux's order. The controller then looks at its pins, as a sink. */
void wake_port() noexcept {
    Bus bus(mt6893_i2c::Bus::I2c5, 1000u);
    uint8_t mode = 0u, control = 0u;
    if (!bus.read(kPort, kModeReg, &mode, 1u) || !bus.read(kPort, mt6893_charge::kControlReg, &control, 1u)) {
        klog("[MT6893-5V] the port controller does not answer\n");
        return;
    }
    if (mode == kModeAwake && (control & ~1u) == mt6893_charge::kControlPlain) return;
    const char *how = "unknown settings, left as they are";
    if (mode == kModeAsleep && control == kControlAsleep)
        how = write(bus, kPort, mt6893_charge::kControlReg, mt6893_charge::kControlPlain) &&
                      write(bus, kPort, kModeReg, kModeAwake)
                  ? "now awake"
                  : "NOT awake, it does not keep what is written";
    klog("[MT6893-5V] port controller as found: 8f=%x 1c=%x: %s\n", mode, control, how);
}

} // namespace

bool quiesce(uint32_t wait_ms, bool quiet) noexcept {
    set(g_stopping, true);
    if (!is(g_started)) return true;
    Bus bus(mt6893_i2c::Bus::I2c5, wait_ms, quiet); /* the thread may be just switching them on */
    if (!bus.ready()) return false;
    if (!is(g_ours) && !is(g_asking)) return true;
    bool off = false;
    for (uint32_t i = 0u; i < kTries && !off; ++i)
        off = (!is(g_ours) || switch_off(bus)) && show(bus, {kRoleReg, kRoleBoth});
    if (!quiet) klog("[MT6893-5V] 5 V off: %s\n", off ? "ok" : "NOT CONFIRMED");
    return off;
}

void check_alive(uint32_t wait_ms) noexcept {
    const uint64_t now = now_usec();
    if (!is(g_ours) || now - __atomic_load_n(&g_alive_us, __ATOMIC_ACQUIRE) < kSilentMs * 1000ull) return;
    klog("[MT6893-5V] NOBODY LOOKS AFTER THE 5 V: off\n");
    if (!quiesce(wait_ms)) __atomic_store_n(&g_alive_us, now, __ATOMIC_RELEASE); /* again after kSilentMs */
}

void start() noexcept {
    if (mt6893_safety::without_linux()) wake_port();
    int value = -1;
    if (!kpi_PE_parse_boot_argn("malum_usb_5v", &value, sizeof(value)))
        value = mt6893_safety::from_bootloader() ? 1 : 0;
    if (value != 1) return;
    uint8_t volts = 0u, limit = 0u;
    {
        Bus bus(mt6893_i2c::Bus::I2c5, 1000u);
        if (!bus.read(kCharger, kBoostVoltsReg, &volts, 1u) ||
            !bus.read(kCharger, kBoostLimitReg, &limit, 1u)) {
            klog("[MT6893-5V] off: the charger does not answer\n");
            return;
        }
    }
    klog("[MT6893-5V] on for a device on the port while no cable gives power: %d mV, limit %#x\n",
         boost_mv(volts), limit);
    set(g_started, true);
    if (!kpi_IOCreateThread(run, nullptr)) klog("[MT6893-5V] no thread\n");
}

} // namespace malum::mt6893_port_power
