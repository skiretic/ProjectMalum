/* 5 V out of the USB-C port of the Retroid Pocket 4 Pro, from the MT6360's boost converter, for a USB device without a supply of
 * its own. mt6893_port_power.hpp decides, and has the reasons.
 *
 * After a start without Linux it is on; after Linux it does nothing, as Linux's own choice stays. malum_usb_5v=1 has it on after
 * Linux too, malum_usb_5v=0 never. 5 V that somebody else has switched on are left alone. */

#include <stdint.h>

#include "malum_platform.hpp"
#include "mt6893_charge_policy.hpp"
#include "mt6893_i2c.hpp"
#include "mt6893_port_power.hpp"
#include "mt6893_safety.hpp"
#include "vma2_kpi.hpp"

namespace malum::mt6893_port_power {
namespace {

using mt6893_charge::kCharger;
using mt6893_charge::kPort;
using Bus = mt6893_i2c::Session;

constexpr int32_t kLeastMv = 3600, kStopMv = 3500; /* the safety layer stops the device at 3450 */
constexpr uint32_t kMostLines = 40u;

uint32_t g_started, g_stopping; /* atomic */
bool g_ours;                    /* the 5 V are, or may be. Only with the bus held */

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
    for (const Register &r : kRegisters)
        l.ok = l.ok && bus.read(r.chip, r.reg, &(l.*r.to), 1u);
}

/* False: not written, or not kept. */
bool act(Bus &bus, const Step &s) noexcept {
    bool ok = true;
    if (s.boost != Boost::Leave) {
        const bool on = s.boost == Boost::On;
        if (on) g_ours = true;
        ok = write(bus, kCharger, kBoostReg, on ? 1u : 0u);
        if (!on && ok) g_ours = false;
    }
    if (s.port.reg != 0u) ok = write(bus, kPort, s.port.reg, s.port.value) && ok;
    return ok;
}

void run(void *) noexcept {
    Source source;
    const uint64_t start = now_usec();
    uint32_t lines = 0u;
    bool battery = false;
    while (!source.given_up()) {
        const mt6893_safety::Reading r = mt6893_safety::last_reading();
        battery = r.battery_ok && r.mv >= (battery ? kStopMv : kLeastMv);
        Look l;
        l.battery = battery;
        l.now_ms = static_cast<uint32_t>((now_usec() - start) / 1000u);
        Step s;
        bool ok = true;
        {
            Bus bus(mt6893_i2c::Bus::I2c5, 200u, true);
            if (__atomic_load_n(&g_stopping, __ATOMIC_ACQUIRE) != 0u) return;
            look_at(bus, l);
            s = source.step(l);
            ok = act(bus, s);
        }
        if (!ok && l.ok) source.refused();
        if ((s.news || (!ok && l.ok)) && lines < kMostLines) {
            ++lines;
            klog("[MT6893-5V] t=%u ms: %s%s (boost %x %x %x %x, port %x %x %x %x %x %x)\n", l.now_ms,
                 s.news ? s.news : "", ok ? "" : " NOT WRITTEN", l.boost, l.volts, l.watchdog, l.events,
                 l.role, l.control, l.pins, l.power, l.fault, l.listens);
        }
        kpi_IOSleep(s.next_ms);
    }
}

} // namespace

bool quiesce(uint32_t wait_ms) noexcept {
    __atomic_store_n(&g_stopping, 1u, __ATOMIC_RELEASE);
    if (__atomic_load_n(&g_started, __ATOMIC_ACQUIRE) == 0u) return true;
    Bus bus(mt6893_i2c::Bus::I2c5, wait_ms); /* the thread may be just switching them on */
    if (!bus.ready()) return false;
    if (!g_ours) return true;
    const bool off = act(bus, {Boost::Off, {kRoleReg, kRoleBoth}, 0u, nullptr});
    klog("[MT6893-5V] 5 V off: %s\n", off ? "ok" : "NOT CONFIRMED");
    return off;
}

void start() noexcept {
    int value = -1;
    if (!kpi_PE_parse_boot_argn("malum_usb_5v", &value, sizeof(value)))
        value = mt6893_safety::without_linux() ? 1 : 0;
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
    __atomic_store_n(&g_started, 1u, __ATOMIC_RELEASE);
    if (!kpi_IOCreateThread(run, nullptr)) klog("[MT6893-5V] no thread\n");
}

} // namespace malum::mt6893_port_power
