// SPDX-License-Identifier: MIT
/* Fan, temperatures and battery of the Retroid Pocket 4 Pro. The decisions are in mt6893_safety_policy.hpp.
 *
 * Linux's shutdown, which kexec runs, stops the fan and cuts its power. loader.c turns it on again (mt6893_fan_start.h), and
 * the thread here lowers it once it trusts the sensors. The chip's sensors go on measuring as Linux set them up; the one
 * calibration value that is not in their registers comes from Linux (thermal_handover.py). Without it, or if it does not
 * fit, the readings are taken as hot as they can be and the fan stays at full speed. If the first bootloader started
 * loader.c without Linux, the sensors are set up here from the chip's fuse values (mt6893_sensor_start.hpp).
 *
 * The thread also holds the watchdog: it moves the time until which the kernel may restart it (ramlog.h, RL_LAST) a
 * minute ahead. If the thread stops, the device resets into Linux, which has its own protection.
 *
 * No register of the main charger is written here; mt6893_charge.cpp does that, if it is asked to. The second charger is
 * switched off if it is on, because it would charge beyond the battery's limit.
 *
 * Boot-args: malum_safety=0 leaves only the fan at full speed and the amplifiers off, malum_safety=2 never powers off.
 * malum_safety_c=95 and malum_safety_mv=3500 change the two limits, malum_safety_log=10 logs the
 * temperatures every 10 seconds for the whole run. malum_no_linux=1, for tests, has the drivers set up after Linux what else they
 * set up only after the first bootloader (without_linux()); the sensors stay as Linux left them. malum_safety_sim=N pretends a fault, 20 seconds
 * after the start, or malum_safety_sim_s=SECONDS after it (900 at most): 1 a hot chip, 2 an empty battery, 3 no temperature sensors, 4 no
 * battery voltage, 5 a hot chip and an orderly stop that hangs, 6 the thread stops, 7 a chip that heats by 50 C a second while the
 * clocks are up, 8 no more readings of the chip, 9 a chip that heats as fast whatever is asked for, 10 one reading of 125 C every
 * second, 11 like 9 up to 106 C, and then no more readings, 12 like 9 and an orderly stop that hangs, so that only the cut at 112 C
 * is quick. The fan and the power off are real.
 *
 * Sources of the hardware facts: mt6893_safety_proto.hpp. */

#include <stddef.h>
#include <stdint.h>

#include "../../../boards/experimental/retroid-pocket-4-pro/boot/ramlog.h"
#include "malum_platform.hpp"
#include "mt6893_audio_hw.hpp"
#include "mt6893_fan_start.h"
#include "mt6893_heat_stop.hpp"
#include "mt6893_i2c.hpp"
#include "mt6893_pmic.hpp"
#include "mt6893_port_power.hpp"
#include "mt6893_safety.hpp"
#include "mt6893_sched_big.hpp"
#include "mt6893_sensor_start.hpp"
#include "mt6893_safety_policy.hpp"
#include "mt6893_shutdown.hpp"
#include "vma2_kpi.hpp"

namespace malum::mt6893_safety {
namespace {

constexpr uint64_t kLogPhys = 0x2000E0000ULL; /* pack.py LOG_PA */
constexpr uint64_t kResetUnitPhys = 0x10007000ULL; /* the watchdog's block */
constexpr size_t kBlock = 0x1000u;
constexpr uint32_t kHoldS = 60u; /* the thread may stand still this long */
constexpr uint32_t kLogEveryMs = 60000u;
constexpr uint32_t kCharger2Tries = 5u;
constexpr uint32_t kBusEveryMs = 10000u; /* second charger, and amplifiers that did not answer */
constexpr uint32_t kBusSlowestMs = 600000u;
constexpr uint32_t kFrozenMs = 20000u;    /* the last digit always moves */
constexpr uint32_t kFrozenFastMs = 2000u; /* the same with the clocks up */
constexpr uint32_t kSimAtS = 20u, kSimLatestS = 900u;
constexpr uint32_t kFirstRoundMs = 5u;
constexpr int32_t kTooCoolMc = 20000;    /* below what Linux read */
constexpr int32_t kBelowBoardMc = 10000; /* no part of a running chip is that much cooler than the board */

enum Sim : uint32_t {
    kSimNone,
    kSimHot,
    kSimEmpty,
    kSimNoSensor,
    kSimNoBattery,
    kSimHang,
    kSimThread,
    kSimClocks,
    kSimLost,
    kSimDeaf,
    kSimJumps,
    kSimHotLost,
    kSimDeafHang
};

enum : uint32_t { kNotAsked, kAsking, kAnswered };

struct State {
    bool real; /* false: QEMU, no hardware at all */
    MmioRegion top, infra, gpio, pwm, lvts_cpu, lvts_soc, auxadc, log, reset_unit;
    Handover linux_values;
    Fuses fuses; /* after a start without Linux, until the sensors are set up */
    uint32_t
        handover; /* atomic: kNotAsked, kAsking, kAnswered. Everything that take_handover() finds out counts from kAnswered on */
    /* The bootloader's fuse values are there, good or bad, and no record of Linux: nobody has set up the buses. */
    bool no_linux, pretends;
    bool cold;     /* and the values are good: linux_values has only `golden`, and it is from the fuses */
    uint32_t chip; /* Fuses::chip, 0: not known */
    uint32_t cpu_fuses[kCpuFuses]; /* until take_cpu_fuses() */
    bool suspect;                  /* the calibration gives values that cannot be */
    bool compared;
    uint32_t raw_sum, raw_same_since;
    uint32_t sensors_on; /* bit per sensor, for the log */
    uint32_t
        left_alone; /* bit per controller: nobody could set it up or disarm it, so its readings are not believed */
    uint32_t armed;      /* bit per controller: resets the chip by itself (malum_heat_reset=1) */
    uint64_t run_end;    /* RL_LAST as loader.c set it, 0: the watchdog is not restarted */
    uint32_t mode, sim;
    bool stops_end_run; /* atomic */
    uint32_t fan_repairs, fan_start, fan_max, fan_busy;
    uint64_t fan_test; /* atomic: until when in us << 8 | duty, 0: no test */
    bool amplifiers_done;
    int32_t charger2;         /* -1: no answer, -2: not asked yet */
    uint32_t charger2_failed; /* attempts to switch it off */
    uint32_t charge_start, charge_now;
    int32_t cpu_mc[kCpuSensors], gpu_mc[2];
    Reading last;
    uint32_t reading; /* atomic: somebody uses `last` */
    uint64_t start_us;
    bool charge_known;
    uint32_t clocks_up;        /* atomic */
    uint32_t fan_ready;        /* atomic: its registers are mapped and set */
    uint32_t panicking;        /* atomic: only the whole fan from now on */
    const ClockDriver *clocks; /* atomic */
    int32_t sim_mc;
    uint32_t sim_ms;
    uint32_t sim_at_ms;
} g;

uint64_t counter() noexcept {
    uint64_t value = 0u;
#if defined(__aarch64__) && !defined(MALUM_HOST_TEST)
    __asm__ volatile("isb\nmrs %0, cntvct_el0" : "=r"(value));
#else
    value = now_usec();
#endif
    return value;
}

uint32_t argument(const char *name, uint32_t fallback) noexcept {
    int value = 0; /* a number is stored as 32 bits, whatever the buffer */
    return kpi_PE_parse_boot_argn(name, &value, sizeof(value)) ? static_cast<uint32_t>(value) : fallback;
}

bool has_node(const char *path) noexcept {
    const IORegistryPlane *plane = kpi_IORegistryEntry_getPlane("IODeviceTree");
    IORegistryEntry *node =
        plane ? kpi_IORegistryEntry_fromPath(path, plane, nullptr, nullptr, nullptr) : nullptr;
    if (!node) return false;
    kpi_OSObject_release(reinterpret_cast<const OSObject *>(node));
    return true;
}

bool clock_runs(const Clock &c) noexcept {
    if ((g.infra.rd32(c.status) & c.bit) != 0u) {
        g.infra.wr32(c.run, c.bit);
        udelay(100u);
    }
    return (g.infra.rd32(c.status) & c.bit) == 0u;
}

/* Fan. The same steps as in loader.c. */
bool fan_is(uint32_t ticks) noexcept {
    return (g.infra.rd32(FAN_GATE_STATUS) & FAN_GATE_BITS) == 0u &&
           (g.gpio.rd32(FAN_POWER_OUT) & g.gpio.rd32(FAN_POWER_DIR) & FAN_POWER_BIT) != 0u &&
           (g.gpio.rd32(FAN_POWER_MODE) & FAN_POWER_MODE_MASK) == 0u &&
           (g.gpio.rd32(FAN_PIN_MODE) & FAN_PIN_MODE_MASK) == FAN_PIN_MODE_PWM &&
           (g.pwm.rd32(FAN_PWM_ENABLE) & FAN_PWM_CHANNEL) != 0u &&
           g.pwm.rd32(FAN_PWM_PERIOD) == FAN_PERIOD_TICKS - 1u && g.pwm.rd32(FAN_PWM_DUTY) == ticks;
}

/* The PWM runs before the fan has power, so that the fan never sees another speed. */
void set_up_fan(uint32_t ticks) noexcept {
    g.top.wr32(FAN_MUX_CLEAR, FAN_MUX_BITS);
    g.top.wr32(FAN_MUX_UPDATE, FAN_MUX_UPDATE_BIT);
    g.infra.wr32(FAN_GATE_RUN, FAN_GATE_BITS);
    udelay(10u);
    g.pwm.wr32(FAN_PWM_CRYSTAL, 0u);
    g.pwm.wr32(FAN_PWM_CONTROL, FAN_PWM_CONTROL_VALUE);
    g.pwm.wr32(FAN_PWM_PERIOD, FAN_PERIOD_TICKS - 1u);
    g.pwm.wr32(FAN_PWM_DUTY, ticks);
    g.pwm.wr32(FAN_PWM_ENABLE, g.pwm.rd32(FAN_PWM_ENABLE) | FAN_PWM_CHANNEL);
    g.gpio.wr32(FAN_PIN_MODE, (g.gpio.rd32(FAN_PIN_MODE) & ~FAN_PIN_MODE_MASK) | FAN_PIN_MODE_PWM);
    g.gpio.wr32(FAN_POWER_OUT, g.gpio.rd32(FAN_POWER_OUT) | FAN_POWER_BIT);
    g.gpio.wr32(FAN_POWER_DIR, g.gpio.rd32(FAN_POWER_DIR) | FAN_POWER_BIT);
    g.gpio.wr32(FAN_POWER_MODE, g.gpio.rd32(FAN_POWER_MODE) & ~FAN_POWER_MODE_MASK);
}

uint32_t panic_ticks() noexcept {
    return FAN_PERIOD_TICKS * g.fan_max / FAN_FULL - 1u;
}

/* This thread may still run on its core when another one panics. Whatever it wrote, the panic's speed comes last: either its write
 * is later than the one here, or this sees its mark. */
void after_panic(uint32_t ticks) noexcept {
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (__atomic_load_n(&g.panicking, __ATOMIC_ACQUIRE) != 0u && ticks != panic_ticks())
        g.pwm.wr32(FAN_PWM_DUTY, panic_ticks());
}

bool set_fan(uint32_t duty) noexcept {
    if (!g.real) return true;
    if (__atomic_load_n(&g.panicking, __ATOMIC_ACQUIRE) != 0u) duty = kDutyFull;
    if (duty > g.fan_max) duty = g.fan_max;
    const uint32_t ticks = FAN_PERIOD_TICKS * duty / FAN_FULL - 1u;
    /* Reads of the block with its clock stopped could hang: fan_is() looks at the clock first. */
    if (fan_is(ticks)) return true;
    if ((g.infra.rd32(FAN_GATE_STATUS) & FAN_GATE_BITS) == 0u) {
        g.pwm.wr32(FAN_PWM_DUTY, ticks);
        after_panic(ticks);
        if (fan_is(ticks)) return true;
    }
    set_up_fan(ticks);
    after_panic(ticks);
    const bool ok = fan_is(ticks);
    if (++g.fan_repairs <= 10u)
        klog("[MT6893-SAFETY] fan set up again: %s\n", ok ? "ok" : "ITS REGISTERS DO NOT KEEP THE VALUES");
    return ok;
}

/* What a measuring program wants, 0: there is none. The whole fan once it has gone silent. */
uint32_t fan_test(uint64_t now_us, bool &silent) noexcept {
    const uint64_t test = __atomic_load_n(&g.fan_test, __ATOMIC_ACQUIRE);
    if (test == 0u) return 0u;
    const bool late = now_us > test >> 8;
    if (late && !silent) klog("[MT6893-SAFETY] fan test: no answer any more, the whole fan\n");
    silent = late;
    if (now_us >
        (test >> 8) + 1000u * static_cast<uint64_t>(kFanTestOverMs)) { /* dead for good: enough noise */
        uint64_t old = test;
        if (__atomic_compare_exchange_n(&g.fan_test, &old, 0u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            klog("[MT6893-SAFETY] fan test: over, back to the rules\n");
        silent = false;
        return 0u;
    }
    return late ? kDutyFull : static_cast<uint32_t>(test & 0xFFu);
}

/* One reading of the chip's sensors: the hottest, if all of the CPU's answer. */
bool read_soc(uint32_t now, bool fast, int32_t (&mc)[kSensors], int32_t &hottest) noexcept {
    if (!clock_runs(kClockLvts)) return false;
    const uint32_t golden = g.linux_values.golden != 0u && !g.suspect ? g.linux_values.golden : kGoldenMax;
    uint32_t index = 0u, sum = 0u, working = 0u;
    hottest = kUnknownMc;
    for (const LvtsController &c : kLvts) {
        const MmioRegion &r = c.cpu ? g.lvts_cpu : g.lvts_soc;
        const bool used =
            (g.left_alone >> (&c - kLvts) & 1u) == 0u && (r.rd32(c.offset + kLvtsClock) & 1u) != 0u;
        const uint32_t on = used ? r.rd32(c.offset + kLvtsEnable) : 0u;
        for (uint32_t i = 0u; i < c.sensors; ++i, ++index) {
            mc[index] = kUnknownMc;
            if ((on & (1u << i)) == 0u || r.rd32(c.offset + kLvtsScale + 4u * i) == 0u) continue;
            uint32_t value = 0u;
            const bool answered = platform::wait_us_until(kLvtsTimeoutUs, 50u, [&] {
                value = r.rd32(c.offset + kLvtsReading + 4u * i);
                return (value & kLvtsValid) != 0u && (value & 0xFFFFu) != 0u;
            });
            const int32_t t = lvts_mc(value, golden);
            if (!answered || !plausible_mc(t)) continue;
            mc[index] = t;
            working |= 1u << index;
            if (index < kCpuSensors) sum = sum * 31u + (value & 0xFFFFu);
            if (t > hottest) hottest = t;
        }
    }
    g.sensors_on = working;
    if (sum != g.raw_sum) {
        g.raw_sum = sum;
        g.raw_same_since = now;
    }
    constexpr uint32_t all = (1u << kCpuSensors) - 1u;
    return (working & all) == all && now - g.raw_same_since < (fast ? kFrozenFastMs : kFrozenMs);
}

bool read_board(int32_t &mc) noexcept {
    MmioRegion &r = g.auxadc;
    if (!clock_runs(kClockAuxadc)) return false;
    if ((r.rd32(kAuxadcPower) & kAuxadcPowerOn) == 0u) {
        r.wr32(kAuxadcPower, r.rd32(kAuxadcPower) | kAuxadcPowerOn);
        kpi_IOSleep(1u);
    }
    r.wr32(kAuxadcRequest, r.rd32(kAuxadcRequest) & ~1u);
    if (!platform::wait_us_until(kAuxadcTimeoutUs, 20u,
                                 [&] { return (r.rd32(kAuxadcData) & kAuxadcReady) == 0u; }))
        return false;
    r.wr32(kAuxadcRequest, r.rd32(kAuxadcRequest) | 1u);
    udelay(25u);
    uint32_t value = 0u;
    const bool ready = platform::wait_us_until(kAuxadcTimeoutUs, 20u, [&] {
        if ((r.rd32(kAuxadcStatus) & 1u) != 0u) return false;
        value = r.rd32(kAuxadcData);
        return (value & kAuxadcReady) != 0u;
    });
    return ready && board_mc(value, mc);
}

/* The latch keeps the halves of the counter together. It is released whatever happens in between. */
bool read_gauge(mt6893_pmic::Session &pmic, uint16_t &current, uint32_t &charge) noexcept {
    const auto latched = [&](bool wanted) {
        uint16_t v = 0u;
        return platform::wait_us_until(
            20000u, 20u, [&] { return pmic.read(kGaugeLatch, v) && ((v & kGaugeLatched) != 0u) == wanted; });
    };
    if (!pmic.update(kGaugeLatch, kGaugeLatchRead, kGaugeLatchRead)) return false;
    uint16_t low = 0u, high = 0u;
    const bool ok = latched(true) && pmic.read(kGaugeCurrent, current) && pmic.read(kGaugeCharge, low) &&
                    pmic.read(kGaugeCharge + 2u, high);
    (void)pmic.update(kGaugeLatch, kGaugeLatchClear, kGaugeLatchClear);
    (void)pmic.update(kGaugeLatch, kGaugeLatchRead, 0u);
    (void)latched(false);
    (void)pmic.update(kGaugeLatch, kGaugeLatchClear, 0u);
    charge = static_cast<uint32_t>(high) << 16 | low;
    return ok;
}

void read_battery(Sample &s, bool fast) noexcept {
    mt6893_pmic::Session pmic(fast ? kFastMs : 500u);
    if (!pmic.ready()) return;
    uint16_t raw = 0u;
    if (pmic.update(kVoltageRequest, 1u, 1u)) {
        kpi_IOSleep(2u); /* 128 samples of 10 us */
        const bool ready = platform::wait_us_until(
            32000u, 100u, [&] { return pmic.read(kVoltageData, raw) && (raw & kVoltageReady) != 0u; });
        (void)pmic.update(kVoltageRequest, 1u, 0u);
        s.mv = battery_mv(raw);
        s.mv_ok = ready && plausible_mv(s.mv);
    }
    uint16_t current = 0u;
    uint32_t charge = 0u;
    s.ma_ok = read_gauge(pmic, current, charge);
    if (!s.ma_ok) return;
    s.ma = gauge_ma(current);
    if (!g.charge_known) g.charge_start = charge;
    g.charge_known = true;
    g.charge_now = charge;
}

/* True: read back as off. First its watchdog: when that runs out, the chip goes back to its start values, which charge. */
bool switch_off_charger2(mt6893_i2c::Session &bus, uint8_t &control) noexcept {
    constexpr uint8_t kChip = mt6893_i2c::kSecondCharger;
    const uint8_t found = control;
    uint8_t part = 0u, timer = 0u;
    const char *why = nullptr;
    if (!bus.read(kChip, kCharger2Part, &part, 1u) || !bus.read(kChip, kCharger2Timer, &timer, 1u))
        why = "it does not answer";
    else if (!charger2_known(part))
        why = "another chip";
    else if ((found & kCharger2Converter) != 0u)
        why = "it gives 5 V to the port";
    else if ((found & 0x0Eu) != 0x0Au || (timer & 0xC7u) != 0x87u)
        why = "unknown settings";
    if (!why && (timer & kCharger2Watchdog) != 0u) {
        const uint8_t stop[2] = {kCharger2Timer, static_cast<uint8_t>(timer & ~kCharger2Watchdog)};
        if (!bus.write(kChip, stop, 2u) || !bus.read(kChip, kCharger2Timer, &timer, 1u) ||
            (timer & kCharger2Watchdog) != 0u)
            why = "its watchdog does not stop";
    }
    if (!why) {
        const uint8_t off[2] = {kCharger2Control,
                                static_cast<uint8_t>(found & ~(kCharger2On | kCharger2Restart))};
        if (!bus.write(kChip, off, 2u) || !bus.read(kChip, kCharger2Control, &control, 1u) ||
            (control & kCharger2On) != 0u)
            why = "it stays on";
    }
    klog("[MT6893-SAFETY] second charger was on (%#x, chip %#x), %s%s\n", found, part,
         why ? "NOT switched off: " : "now off", why ? why : "");
    return !why;
}

/* Linux switches the second charger off before kexec; the first bootloader leaves it charging up to 4.40 V. If it stays on,
 * only the battery's voltage protects it. */
void check_second_charger(uint32_t wait_ms) noexcept {
    uint8_t control = 0u, status = 0u;
    int32_t state = -1;
    {
        mt6893_i2c::Session bus(mt6893_i2c::Bus::I2c3, wait_ms);
        if (bus.read(mt6893_i2c::kSecondCharger, kCharger2Control, &control, 1u))
            state = (control & kCharger2On) != 0u;
        if (state == 1 && g.charger2_failed < kCharger2Tries) {
            if (switch_off_charger2(bus, control))
                state = 0;
            else
                ++g.charger2_failed;
        }
        if (state == 1 && bus.read(mt6893_i2c::kSecondCharger, kCharger2Status, &status, 1u) &&
            (status & kCharger2Charging) != 0u)
            state = 2;
    }
    if (state != g.charger2)
        klog("[MT6893-SAFETY] second charger: %s (%#x %#x)\n",
             state < 0    ? "no answer"
             : state == 0 ? "off"
             : state == 1 ? "ON, WITHOUT CONTROL, not charging now"
                          : "ON, WITHOUT CONTROL, CHARGING",
             control, status);
    __atomic_store_n(&g.charger2, state, __ATOMIC_RELEASE);
}

/* One controller of the sensors, for mt6893_sensor_start.hpp and mt6893_heat_stop.hpp. */
struct Controller {
    const MmioRegion &block;
    uint32_t base;
    uint32_t rd32(uint32_t offset) const noexcept { return block.rd32(base + offset); }
    void wr32(uint32_t offset, uint32_t value) const noexcept { block.wr32(base + offset, value); }
    uint64_t now_us() const noexcept { return now_usec(); }
    void spin_us(uint32_t us) const noexcept { udelay(us); }
    void sleep_ms(uint32_t ms) const noexcept { kpi_IOSleep(ms); }
    uint32_t reset_rd(uint32_t offset) const noexcept { return g.reset_unit.rd32(offset); }
    void reset_wr(uint32_t offset, uint32_t value) const noexcept { g.reset_unit.wr32(offset, value); }
    bool clock_runs() const noexcept { return (rd32(kLvtsClock) & 1u) != 0u; }
};
Controller controller(uint32_t i) noexcept {
    return {kLvts[i].cpu ? g.lvts_cpu : g.lvts_soc, kLvts[i].offset};
}

/* The chip's own reset on overheating (mt6893_heat_stop.hpp), the last net below the limits of this file. Off without
 * malum_heat_reset. It has to be disarmed before the sensors change, before another system starts and before sleep: a sensor
 * that isn't measured reads 0, and that is hotter than any limit. */
namespace heat_reset {
constexpr uint32_t kInterrupts = 0x0Cu, kChoice = 0xC0u, kLimits[] = {0xC4u, 0xC8u, 0xCCu};
constexpr uint32_t kMap = 0x40u, kStages = 0x10u, kStage3 = 1u << 31, kOffset = 0xFFFFu;
constexpr uint32_t kShield = 0x3FFFu;   /* added to a reading: far colder than any limit */
constexpr uint32_t kTenDegrees = 649u;  /* in units of a reading */
constexpr uint32_t kHeatBit = 1u << 18; /* in both registers of the reset unit */
constexpr int32_t kLimitMc = 117000;
constexpr uint32_t kCpuAndGpu[] = {0u, 1u, 2u, 4u}; /* controllers; the first sensor of each */
constexpr uint32_t kUnitListens = 0x30u, kUnitInterrupts = 0x34u;

/* A limit in degrees: the number itself would tell this chip's calibration. */
int32_t limit_c(uint32_t limit) noexcept {
    return limit == 0u ? 0 : lvts_mc(limit, g.linux_values.golden) / 1000;
}
void log_unit() noexcept {
    klog("[MT6893-SAFETY] as found: reset unit %#x %#x\n", g.reset_unit.rd32(kUnitListens),
         g.reset_unit.rd32(kUnitInterrupts));
}
/* What an earlier program has set. */
struct Found {
    uint32_t measured, map, scale[4], interrupts, choice, limits[3];
    bool any() const noexcept { return (choice | limits[0] | limits[1] | limits[2]) != 0u; }
};
/* Reads only. The controller's clock has to run. */
Found look(const Controller &c) noexcept {
    Found f{c.rd32(kLvtsEnable), c.rd32(kMap), {}, c.rd32(kInterrupts), c.rd32(kChoice), {}};
    for (uint32_t n = 0u; n < 4u; ++n)
        f.scale[n] = c.rd32(kLvtsScale + 4u * n);
    for (uint32_t n = 0u; n < 3u; ++n)
        f.limits[n] = c.rd32(kLimits[n]);
    return f;
}
void log_found(uint32_t i, const Found &f) noexcept {
    klog("[MT6893-SAFETY] as found: sensor controller %u: measures %#x, interrupts %#x, protection %#x, "
         "limits %d %d %d "
         "(0: none)%s\n",
         i, f.measured, f.interrupts, f.choice, limit_c(f.limits[0]), limit_c(f.limits[1]),
         limit_c(f.limits[2]),
         ((f.limits[0] | f.limits[1] | f.limits[2]) >> 16) != 0u ? ", and higher bits" : "");
}
/* From any state. False: this controller's readings are not to be believed. */
bool disarm(uint32_t i) noexcept {
    const Controller c = controller(i);
    if (mt6893_heat_stop::disarm(c, nullptr)) return true;
    g.left_alone |= 1u << i;
    klog("[MT6893-SAFETY] heat reset: controller %u CAN'T BE DISARMED, its sensors are not used. The reset "
         "unit may be "
         "deaf for the others, too (%#x %#x)\n",
         i, g.reset_unit.rd32(kUnitListens), g.reset_unit.rd32(kUnitInterrupts));
    return false;
}
/* Null if the limits that were found mean the same with the sensors as they are set up now, or why not. */
const char *still_right(const Controller &c, const Found &f) noexcept {
    const uint32_t kind = f.choice >> 16 & 3u, one = 1u << (f.choice >> 18 & 3u), now = c.rd32(kLvtsEnable);
    if (kind == 3u) return "nobody knows what it compares";
    const uint32_t compared = kind == 2u ? one : 15u; /* the mean and the maximum are made of all four */
    if (((now ^ f.measured) & compared) != 0u || (now & compared) == 0u || c.rd32(kMap) != f.map)
        return "other sensors are measured now";
    for (uint32_t n = 0u; n < 4u; ++n) {
        if ((now & compared & 1u << n) == 0u) continue;
        const uint32_t scale = c.rd32(kLvtsScale + 4u * n), reading = c.rd32(kLvtsReading + 4u * n);
        const uint32_t apart = scale > f.scale[n] ? scale - f.scale[n] : f.scale[n] - scale;
        if (100u * apart > scale) return "with the new scale it means another temperature";
        if ((reading & kLvtsValid) == 0u) return "a reading is missing";
        if ((reading & 0xFFFFu) + (f.choice & kOffset) < (f.limits[2] & 0xFFFFu) + kTenDegrees)
            return "the limit is less than 10 degrees away";
    }
    return nullptr;
}
bool write_back(const Controller &c, const Found &f) noexcept {
    const auto stays = [&](uint32_t choice) {
        const Found now = look(c);
        return now.choice == choice && now.limits[0] == f.limits[0] && now.limits[1] == f.limits[1] &&
               now.limits[2] == f.limits[2];
    };
    const uint32_t shield = (f.choice & ~kOffset) | kShield;
    c.wr32(kChoice, shield);
    for (uint32_t n = 0u; n < 3u; ++n)
        c.wr32(kLimits[n], f.limits[n]);
    if ((f.interrupts & kStage3) != 0u)
        c.wr32(kInterrupts, c.rd32(kInterrupts) | kStage3); /* part of it for some */
    if (!stays(shield)) return false;
    c.wr32(kStages, kStage3);
    kpi_IOSleep(kFirstRoundMs);
    if ((c.rd32(kStages) & kStage3) != 0u) return false;
    c.wr32(kChoice, f.choice);
    return stays(f.choice);
}
/* The chip had this protection before the set-up of the sensors, and gets it back right after it. */
void put_back(uint32_t i, const Controller &c, const Found &f) noexcept {
    kpi_IOSleep(kFirstRoundMs); /* until the readings are new ones */
    const char *why = still_right(c, f);
    if (!why && !write_back(c, f)) {
        why = "it does not stay";
        (void)disarm(i);
    }
    klog("[MT6893-SAFETY] heat reset: controller %u was armed at %d C before: %s%s\n", i,
         limit_c(f.limits[2]),
         why ? "NOT PUT BACK, the chip protects itself less now: " : "put back as found", why ? why : "");
}
/* What arm() or rehearse() said. False: end here. */
bool log_result(uint32_t i, const char *what, const mt6893_heat_stop::Result &r) noexcept {
    klog("[MT6893-SAFETY] heat reset: controller %u %s: %s%s\n", i, what, r.good ? "good" : "FAILED, ",
         r.failure);
    if (r.clean) return true;
    g.left_alone |= 1u << i;
    klog("[MT6893-SAFETY] heat reset: controller %u could not be put back, its sensors are not used. The "
         "reset unit may "
         "be deaf for the others, too\n",
         i);
    return false;
}
/* malum_heat_reset=1 arms, 2 rehearses on the first controller, 3 on all seven. Called when the sensors have just agreed with the
 * board's, before the first reading is published: it takes a second for each sensor, and until then no clock is up. */
void sensors_trusted() noexcept {
    const uint32_t wanted = argument("malum_heat_reset", 0u);
    if (wanted == 0u || wanted > 3u || g.linux_values.golden == 0u) return;
    if (!clock_runs(kClockLvts)) return;
    log_unit();
    /* From the first arm() on, the reset unit listens to all of them. */
    bool all = g.left_alone == 0u;
    for (uint32_t i = 0u; i < kControllers; ++i)
        if ((g.left_alone >> i & 1u) == 0u) all = disarm(i) && all;
    if (!all) {
        klog("[MT6893-SAFETY] heat reset: NOT ARMED, not every controller is disarmed\n");
        return;
    }
    if (wanted == 1u) {
        for (const uint32_t i : kCpuAndGpu) {
            const Controller c = controller(i);
            const auto r = mt6893_heat_stop::arm(c, 0u, g.linux_values.golden, kLimitMc, true);
            if (r.good) g.armed |= 1u << i;
            if (!log_result(i, "armed at 117 C", r)) break;
        }
        klog("[MT6893-SAFETY] heat reset: armed controllers %#x\n", g.armed);
        return;
    }
    /* The firmware would get an interrupt that nobody asked for. */
    if ((g.reset_unit.rd32(kUnitInterrupts) & kHeatBit) != 0u) {
        klog("[MT6893-SAFETY] heat reset: NOT REHEARSED, the reset unit is set to interrupt\n");
        return;
    }
    for (uint32_t i = 0u; i < (wanted == 2u ? 1u : kControllers); ++i) {
        const Controller c = controller(i);
        if (!log_result(i, "rehearsed", mt6893_heat_stop::rehearse(c, 0u, g.linux_values.golden))) break;
    }
    log_unit();
}
/* Once a minute. One that has lost its setting is taken out. */
void check() noexcept {
    for (uint32_t i = 0u; i < kControllers; ++i) {
        if ((g.armed >> i & 1u) == 0u) continue;
        const Controller c = controller(i);
        if (clock_runs(kClockLvts) &&
            mt6893_heat_stop::still_armed(c, 0u,
                                          mt6893_heat_stop::threshold_for(g.linux_values.golden, kLimitMc)))
            continue;
        g.armed &= ~(1u << i);
        klog("[MT6893-SAFETY] heat reset: controller %u IS NOT ARMED ANY MORE\n", i);
        (void)disarm(i);
    }
}
} // namespace heat_reset

/* Readings that Linux's values contradict mean that the calibration does not belong to this start. Only "too cool" is
 * in doubt; anything hotter is believed. */
void compare_with_linux(const int32_t (&mc)[kSensors], const Sample &s) noexcept {
    if (g.linux_values.golden == 0u || g.compared || !s.soc_ok || !s.board_ok) return;
    g.compared = true;
    const char *why =
        s.soc_mc < s.board_mc - kBelowBoardMc ? "the chip seems cooler than the board" : nullptr;
    for (uint32_t i = 0u; i < kSensors; ++i) {
        const int32_t before = g.linux_values.sensor_mc[i];
        if (g.cold &&
            mc[i] != kUnknownMc) { /* nothing from before to compare with: each one against the board */
            klog("[MT6893-SAFETY] sensor %u: %d\n", i, mc[i]);
            if (mc[i] < s.board_mc - kBelowBoardMc) why = "a sensor seems cooler than the board";
        }
        if (mc[i] == kUnknownMc || before == kUnknownMc) continue;
        klog("[MT6893-SAFETY] sensor %u: Linux %d, now %d\n", i, before, mc[i]);
        if (mc[i] < before - kTooCoolMc) why = "a sensor fell by more than 20 C since Linux";
    }
    if (g.linux_values.board_mc != kUnknownMc)
        klog("[MT6893-SAFETY] board: Linux %d, now %d\n", g.linux_values.board_mc, s.board_mc);
    if (!why) return heat_reset::sensors_trusted();
    g.suspect = true;
    klog("[MT6893-SAFETY] calibration not used: %s\n", why);
}

/* `slow`: also the board and the battery, which need not be known more than once a second. */
Sample measure(uint32_t now, bool up, bool fast, bool slow) noexcept {
    Sample s;
    s.now_ms = now;
    s.clocks_up = up;
    if (g.real) {
        int32_t mc[kSensors];
        s.soc_ok = read_soc(now, fast, mc, s.soc_mc);
        if (slow) {
            s.board_ok = read_board(s.board_mc);
            read_battery(s, fast);
        }
        compare_with_linux(mc, s);
        for (uint32_t i = 0u; i < kCpuSensors; ++i)
            g.cpu_mc[i] = mc[i];
        g.gpu_mc[0] = mc[kGpuSensors];
        g.gpu_mc[1] = mc[kGpuSensors + 1u];
        s.soc_exact = g.linux_values.golden != 0u && !g.suspect;
        s.second_charger_on = g.charger2 > 0;
    } else {
        g.gpu_mc[0] = g.gpu_mc[1] = kUnknownMc;
        s.soc_ok = s.soc_exact = true;
        s.board_ok = s.mv_ok = s.ma_ok = slow;
        s.soc_mc = 45000;
        s.board_mc = 38000;
        s.mv = 3900;
        s.ma = -500;
    }
    if (now < g.sim_at_ms) {
        g.sim_mc = 45000;
        g.sim_ms = now;
        return s;
    }
    const auto after = static_cast<int32_t>(now - g.sim_at_ms);
    switch (g.sim) {
    case kSimHot:
    case kSimHang:
        s.soc_mc = after > 32500 ? 110000 : 45000 + after * 2;
        break;
    case kSimEmpty:
        s.mv = after > 40000 ? 3400 : 3800 - after / 100;
        s.ma = -500;
        break;
    case kSimNoSensor:
        s.soc_ok = s.board_ok = false;
        break;
    case kSimClocks: {
        const auto ms = static_cast<int32_t>(now - g.sim_ms < 1000u ? now - g.sim_ms : 1000u);
        g.sim_ms = now;
        g.sim_mc += up ? 50 * ms : -10 * ms;
        g.sim_mc = g.sim_mc < 45000 ? 45000 : g.sim_mc > 100000 ? 100000 : g.sim_mc;
        s.soc_mc = g.sim_mc;
        break;
    }
    case kSimDeaf:
    case kSimDeafHang:
        s.soc_mc = after > 1600 ? 125000 : 45000 + after * 50;
        break;
    case kSimHotLost:
        s.soc_mc = after > 1220 ? 106000 : 45000 + after * 50;
        s.soc_ok = after < 2000;
        break;
    case kSimJumps:
        if (now - g.sim_ms < 1000u) break;
        g.sim_ms = now;
        s.soc_mc = 125000;
        break;
    case kSimLost:
        s.soc_ok = false;
        break;
    case kSimNoBattery:
        s.mv_ok = s.ma_ok = false;
        break;
    default:
        break;
    }
    return s;
}

/* Let the kernel restart the watchdog for another `seconds`, but not beyond the run limit. */
void hold_watchdog(uint32_t seconds) noexcept {
    const uint64_t end = __atomic_load_n(&g.run_end, __ATOMIC_ACQUIRE);
    if (end == 0u) return;
    const uint64_t until = counter() + seconds * g.log.rd64(RL_HZ);
    g.log.wr64(RL_LAST, until < end ? until : end);
}

void print(const Sample &s, const Decision &d, uint32_t seconds) noexcept {
    klog("[MT6893-SAFETY] t=%u s: chip %s%d (sensors %#x), GPU %d %d, board %d, fan %u/255%s\n", seconds,
         !s.soc_ok     ? "? "
         : s.soc_exact ? ""
                       : "at most ",
         s.soc_ok ? s.soc_mc : 0, g.sensors_on, g.gpu_mc[0] != kUnknownMc ? g.gpu_mc[0] : -1,
         g.gpu_mc[1] != kUnknownMc ? g.gpu_mc[1] : -1, s.board_ok ? s.board_mc : -1,
         d.duty < g.fan_max ? d.duty : g.fan_max, d.fan_forced ? " (sensors)" : "");
    klog("[MT6893-SAFETY] t=%u s: battery %d mV, average %d, %s%d mA, about %u %%, %d uAh since the start\n",
         seconds, s.mv_ok ? s.mv : -1, d.average_mv, s.ma_ok ? "" : "? ", s.ma,
         s.mv_ok ? battery_percent(s.mv, s.ma) : 0u, gauge_uah(g.charge_start, g.charge_now));
}

void set_confirmed(bool off) noexcept {
    __atomic_store_n(&g.amplifiers_done, off, __ATOMIC_RELEASE);
}

/* The watching thread never waits for a reader: this sample is then not published, the next one is. */
void publish(const Sample &s, const Decision &d, bool fan_ok) noexcept {
    if (__atomic_exchange_n(&g.reading, 1u, __ATOMIC_ACQUIRE) != 0u) return;
    Reading &r = g.last;
    r.protects = g.mode == 1u && g.fan_max == kDutyFull;
    r.stopping = d.stop != Stop::None;
    r.soc_ok = s.soc_ok;
    r.board_ok = s.board_ok;
    r.exact = s.soc_exact;
    r.fast = s.clocks_up && fan_ok;
    r.soc_mc = s.soc_mc;
    r.board_mc = s.board_mc;
    r.mv = s.mv;
    r.ma = s.ma;
    r.battery_ok = s.mv_ok && s.ma_ok;
    r.charge_uah = g.charge_known ? gauge_uah(g.charge_start, g.charge_now) : 0;
    r.min_mc = g.cpu_mc[0];
    for (uint32_t i = 0u; i < kCpuSensors; ++i) {
        r.cpu_mc[i] = g.cpu_mc[i];
        if (g.cpu_mc[i] < r.min_mc) r.min_mc = g.cpu_mc[i]; /* a missing one is the least of all */
    }
    for (uint32_t i = 0u; i < 2u; ++i)
        r.gpu_mc[i] = g.gpu_mc[i];
    r.duty = d.duty;
    r.at_ms = s.now_ms;
    __atomic_store_n(&g.reading, 0u, __ATOMIC_RELEASE);
}

void watch(void *) {
    Policy policy(limits_from(static_cast<int32_t>(argument("malum_safety_c", 0u)),
                              static_cast<int32_t>(argument("malum_safety_mv", 0u))),
                  g.fan_start, g.fan_busy);
    const uint64_t start = now_usec();
    __atomic_store_n(&g.start_us, start, __ATOMIC_RELEASE);
    const uint32_t log_s = argument("malum_safety_log", 0u);
    const uint32_t log_every = log_s == 0u || log_s > 60u ? kLogEveryMs : 1000u * log_s;
    uint32_t log_at = 0u, bus_at = 0u, bus_every = kBusEveryMs, slow_at = 0u, armed_at = 0u;
    Sample known; /* with the last board and battery */
    bool forced = false, soon = false, test_silent = false;
    Stop reported = Stop::None;
    for (;;) {
        const auto now = static_cast<uint32_t>((now_usec() - start) / 1000u);
        if (g.sim == kSimThread && now >= g.sim_at_ms) {
            klog("[MT6893-SAFETY] simulated: the thread stops at %u s\n", now / 1000u);
            return;
        }
        const bool up = __atomic_load_n(&g.clocks_up, __ATOMIC_ACQUIRE) != 0u, fast = up || soon;
        const ClockDriver *const clocks = __atomic_load_n(&g.clocks, __ATOMIC_ACQUIRE);
        const bool slow = !fast || now >= slow_at;
        if (slow) slow_at = now + kBatteryEveryMs;
        /* With the clocks up not both in one round: a reading must not get old. */
        if (g.real && now >= bus_at && !(fast && slow)) {
            const uint32_t wait_ms = fast ? kFastMs : 500u;
            check_second_charger(wait_ms);
            if (!amplifiers_confirmed()) set_confirmed(amplifiers_off(wait_ms, false));
            /* A chip that does not answer is asked less and less often: each time fills the console. */
            const bool all_well = g.amplifiers_done && g.charger2 >= 0;
            bus_every = all_well                         ? kBusEveryMs
                        : bus_every < kBusSlowestMs / 2u ? 2u * bus_every
                                                         : kBusSlowestMs;
            bus_at = now + bus_every;
        }
        mt6893_port_power::check_alive(fast ? kFastMs : 500u);
        mt6893_audio::hw::check_alive();
        Sample s = measure(now, up, fast, slow);
        s.test_duty = fan_test(now_usec(), test_silent);
        s.still_fast = clocks && clocks->still_fast && clocks->still_fast();
        s.given_up = clocks && clocks->given_up && clocks->given_up();
        if (!g.real) /* every simulated core is as warm as the chip */
            for (int32_t &t : g.cpu_mc)
                t = s.soc_ok ? s.soc_mc : kUnknownMc;
        const Decision d = policy.step(s);
        if (d.cut && g.mode != 2u) mt6893_shutdown::cut_power(stop_name(d.stop));
        soon = d.next_ms <= kFastMs;
        const bool fan_ok = set_fan(d.duty);
        hold_watchdog(kHoldS);
        if (!slow) {
            s.board_ok = known.board_ok;
            s.board_mc = known.board_mc;
            s.mv_ok = known.mv_ok;
            s.mv = known.mv;
            s.ma_ok = known.ma_ok;
            s.ma = known.ma;
        }
        known = s;
        publish(s, d, fan_ok);
        if (s.soc_ok) mt6893_sched_big::heat(s.soc_mc);
        if (clocks && !clocks->check(now_usec())) clocks_up(false);
        if (g.armed != 0u && now >= armed_at) {
            heat_reset::check();
            armed_at = now + kLogEveryMs;
        }
        if (now >= log_at || d.fan_forced != forced || d.stop != reported) {
            print(s, d, now / 1000u);
            if (now >= log_at) log_at = now + (now < 60000u && log_every > 10000u ? 10000u : log_every);
        }
        forced = d.fan_forced;
        if (d.stop != Stop::None) {
            if (d.stop != reported && g.mode == 2u)
                klog("[MT6893-SAFETY] WOULD POWER OFF: %s (malum_safety=2)\n", stop_name(d.stop));
            if (g.mode == 2u && __atomic_load_n(&g.stops_end_run, __ATOMIC_ACQUIRE)) end_run(0u);
            if (g.mode != 2u) {
                mt6893_shutdown::power_off(stop_name(d.stop), grace_ms(d.stop),
                                           g.sim != kSimHang && g.sim != kSimDeafHang);
                mt6893_shutdown::check_deadline();
            }
        }
        reported = d.stop;
        kpi_IOSleep(d.next_ms);
    }
}

bool map_all() noexcept {
    return g.top.map(FAN_TOPCKGEN_PA, kBlock) && g.infra.map(FAN_INFRA_PA, kBlock) &&
           g.gpio.map(FAN_GPIO_PA, kBlock) && g.pwm.map(FAN_PWM_PA, kBlock) &&
           g.lvts_cpu.map(kLvtsCpuPhys, kBlock) && g.lvts_soc.map(kLvtsSocPhys, kBlock) &&
           g.auxadc.map(kAuxadcPhys, kBlock) && g.reset_unit.map(kResetUnitPhys, kBlock);
}

/* The same for the fuse values, which only a start without Linux has. */
void take_fuses(const MmioRegion &page) noexcept {
    uint8_t data[kFusesMaxBytes]; /* 1 KiB of the stack: the kext has little room for static data */
    if (page.rd64(kFusesAt) != kFusesMagic) return;
    g.no_linux = g.linux_values.golden == 0u;
    const uint32_t size = page.rd32(kFusesAt + 8u), crc = page.rd32(kFusesAt + 12u);
    const uint32_t bytes = size < kFusesMaxBytes ? size : kFusesMaxBytes;
    mem_zero(data, sizeof(data));
    for (uint32_t i = 0u; i < bytes; i += 4u) {
        const uint32_t word = page.rd32(kFusesData + i);
        for (uint32_t b = 0u; b < 4u; ++b)
            data[i + b] = static_cast<uint8_t>(word >> (8u * b));
        page.wr32(kFusesData + i, 0u);
    }
    page.wr64(kFusesAt, 0u);
    page.wr64(kFusesAt + 8u, 0u);
    const char *why = !g.no_linux ? "Linux's record is there" : read_fuses(data, size, crc, g.fuses);
    for (uint8_t &b : data)
        *const_cast<volatile uint8_t *>(&b) = 0u;
    klog("[MT6893-SAFETY] fuse values from the bootloader: %s%s\n", why ? "not used, " : "ok",
         why ? why : "");
    if (why) return;
    g.cold = true;
    g.linux_values.golden = g.fuses.golden;
    g.chip = g.fuses.chip;
    static_assert(kCpuFuses == kFuseCpuWords);
    for (uint32_t i = 0u; i < kCpuFuses; ++i)
        g.cpu_fuses[i] = g.fuses.cpu[i];
}

/* Settings that do not read back are only logged: whether each of them can be read is not known. */
void log_settings(uint32_t i, const Controller &c) noexcept {
    namespace start = mt6893_sensor_start::detail;
    constexpr uint32_t kSettings[][2] = {{start::reg_time_unit, start::time_unit_value},
                                         {start::reg_pauses, start::pauses_value},
                                         {start::reg_filter, start::filter_value},
                                         {start::reg_sensor_map, start::sensor_map_value},
                                         {start::reg_rule, start::rule_value}};
    for (const auto &[offset, wanted] : kSettings)
        if (const uint32_t now = c.rd32(offset); now != wanted)
            klog("[MT6893-SAFETY] sensor controller %u: %#x reads %#x, not %#x\n", i, offset, now, wanted);
}

/* Null, or why this controller is not used. It is then not measuring, and read_soc() counts its sensors as missing. */
const char *set_up_controller(uint32_t i, uint32_t first, uint32_t &replaced) noexcept {
    const Controller c = controller(i);
    const bool stood = !c.clock_runs();
    if (stood) {
        c.wr32(kLvtsClock, 1u);
        if (!c.clock_runs()) return "its clock does not run";
    }
    const heat_reset::Found found = heat_reset::look(c);
    if (stood) heat_reset::log_found(i, found);
    /* Only if there is something to take away: a sensor that isn't measured for a moment would reset the chip. */
    if (found.any() && !heat_reset::disarm(i)) return "it could not be disarmed";
    const auto result =
        mt6893_sensor_start::start_measuring(c, kLvts[i].sensors, g.fuses.gain + first, g.fuses.clock[i]);
    replaced += result.factory_counts;
    const char *why = result.ready ? nullptr : result.failure;
    if (!why && result.factory_counts == kLvts[i].sensors) { /* perhaps nothing answered at all */
        c.wr32(kLvtsEnable, 0u);
        why = "none of its own counts can be right";
    }
    if (found.any() && !why) heat_reset::put_back(i, c, found);
    if (found.any() && why)
        klog("[MT6893-SAFETY] heat reset: controller %u was armed before and can't be now, the chip protects "
             "itself less\n",
             i);
    if (why) return why;
    log_settings(i, c);
    return nullptr;
}

void set_up_sensors() noexcept {
    uint32_t ready = 0u, replaced = 0u, first = 0u;
    if (clock_runs(kClockLvts)) {
        /* Before anything is written. A controller whose clock stands is not read: that could hang. */
        heat_reset::log_unit();
        for (uint32_t i = 0u; i < kControllers; ++i)
            if (const Controller c = controller(i); c.clock_runs())
                heat_reset::log_found(i, heat_reset::look(c));
            else
                klog("[MT6893-SAFETY] as found: sensor controller %u has no clock\n", i);
        for (uint32_t i = 0u; i < kControllers; first += kLvts[i++].sensors)
            if (const char *const why = set_up_controller(i, first, replaced))
                klog("[MT6893-SAFETY] sensor controller %u NOT USED: %s\n", i, why);
            else
                ++ready;
        /* Readings from before may still be marked as valid until the first round is over, after about 2 ms. */
        kpi_IOSleep(kFirstRoundMs);
    }
    g.fuses = {};
    klog("[MT6893-SAFETY] sensors set up: %u of %u controllers, %u sensors with the factory's count\n", ready,
         kControllers, replaced);
}

/* Take the record out of the memory that loader.c left it in. */
void take_handover() noexcept {
    uint8_t record[kHandoverBytes] = {};
    uint64_t size = 0u;
    MmioRegion page;
    const bool mapped = page.map(kHandoverPhys, kBlock);
    if (mapped && page.rd64(0u) == kHandoverMagic) {
        size = page.rd64(8u);
        for (uint32_t i = 0u; i < kHandoverBytes; i += 4u) {
            const uint32_t word = page.rd32(kHandoverData + i);
            for (uint32_t b = 0u; b < 4u; ++b)
                record[i + b] = static_cast<uint8_t>(word >> (8u * b));
            page.wr32(kHandoverData + i, 0u);
        }
        page.wr64(0u, 0u);
    }
    const char *why = read_handover(record, size, g.linux_values);
    g.fan_start = fan_start_duty(record, size);
    klog("[MT6893-SAFETY] calibration from Linux: %s%s\n", why ? "none, " : "ok", why ? why : "");
    if (mapped) take_fuses(page);
    if (!g.no_linux && argument("malum_no_linux", 0u) == 1u) {
        klog("[MT6893-SAFETY] TEST: the drivers set up what Linux has set up already\n");
        g.no_linux = g.pretends = true;
    }
    if (why && !g.cold)
        klog("[MT6893-SAFETY] the chip is taken as hot as it can be, and the fan stays at full speed\n");
}

/* Once, for whoever asks first: the USB driver does on the first PCI access, long before start(). */
bool know_start() noexcept {
    uint32_t state = kNotAsked;
    if (__atomic_compare_exchange_n(&g.handover, &state, kAsking, false, __ATOMIC_ACQ_REL,
                                    __ATOMIC_ACQUIRE)) {
        g.real = has_node("/arm-io/mt6893-safety");
        if (g.real || has_node("/arm-io/mt6893-safety-sim")) take_handover();
        __atomic_store_n(&g.handover, kAnswered, __ATOMIC_RELEASE);
    } else {
        while (__atomic_load_n(&g.handover, __ATOMIC_ACQUIRE) != kAnswered)
            kpi_IOSleep(1u);
    }
    return g.real;
}

} // namespace

bool from_bootloader() noexcept {
    return know_start() && g.no_linux && !g.pretends;
}
uint32_t chip_class() noexcept {
    return g.chip;
}
bool take_cpu_fuses(uint32_t (&words)[kCpuFuses]) noexcept {
    for (uint32_t i = 0u; i < kCpuFuses; ++i) {
        words[i] = g.cpu_fuses[i];
        *const_cast<volatile uint32_t *>(&g.cpu_fuses[i]) = 0u;
    }
    return g.cold;
}

bool amplifiers_confirmed() noexcept {
    return g.real && __atomic_load_n(&g.amplifiers_done, __ATOMIC_ACQUIRE);
}

bool without_linux() noexcept {
    (void)know_start();
    return g.no_linux;
}
bool second_charger_off() noexcept {
    return g.real && g.mode != 0u && __atomic_load_n(&g.charger2, __ATOMIC_ACQUIRE) == 0;
}

Reading last_reading() noexcept {
    while (__atomic_exchange_n(&g.reading, 1u, __ATOMIC_ACQUIRE) != 0u)
        kpi_IOSleep(1u);
    Reading r = g.last;
    __atomic_store_n(&g.reading, 0u, __ATOMIC_RELEASE);
    const uint64_t start = __atomic_load_n(&g.start_us, __ATOMIC_ACQUIRE);
    r.now_ms = start == 0u ? 0u : static_cast<uint32_t>((now_usec() - start) / 1000u);
    return r;
}

void clocks_up(bool up) noexcept {
    __atomic_store_n(&g.clocks_up, up ? 1u : 0u, __ATOMIC_RELEASE);
}
void panicked() noexcept {
    __atomic_store_n(&g.panicking, 1u, __ATOMIC_SEQ_CST);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    /* With its clock stopped or the pin given away the PWM is left alone: a read of the block could hang. */
    if (__atomic_load_n(&g.fan_ready, __ATOMIC_ACQUIRE) == 0u ||
        (g.infra.rd32(FAN_GATE_STATUS) & FAN_GATE_BITS) != 0u)
        return;
    g.pwm.wr32(FAN_PWM_DUTY, panic_ticks());
}
bool test_fan(uint32_t percent) noexcept {
    if (percent != 0u && (percent < 30u || percent > 100u)) return false;
    __atomic_store_n(&g.fan_test,
                     percent == 0u ? 0u : (now_usec() + 1000u * kFanTestMs) << 8 | duty_of(percent),
                     __ATOMIC_RELEASE);
    return true;
}
void stops_end_run() noexcept {
    __atomic_store_n(&g.stops_end_run, true, __ATOMIC_RELEASE);
}
void end_run(uint32_t seconds) noexcept {
    const uint64_t end = __atomic_load_n(&g.run_end, __ATOMIC_ACQUIRE);
    if (end == 0u) return;
    const uint64_t until = counter() + seconds * g.log.rd64(RL_HZ);
    if (until < end) __atomic_store_n(&g.run_end, until, __ATOMIC_RELEASE);
    hold_watchdog(0u);
}
void set_clock_driver(const ClockDriver *driver) noexcept {
    __atomic_store_n(&g.clocks, driver, __ATOMIC_RELEASE);
}
void take_clocks_back() noexcept {
    if (const ClockDriver *const clocks = __atomic_load_n(&g.clocks, __ATOMIC_ACQUIRE))
        clocks->to_start_rows();
}

bool amplifiers_off(uint32_t wait_ms, bool for_good) noexcept {
    if (for_good) mt6893_i2c::forbid_amplifiers(); /* first: the bus may be busy for longer than wait_ms */
    if (!g.real) return true;
    mt6893_i2c::Session bus(mt6893_i2c::Bus::I2c7, wait_ms);
    bool all = bus.ready();
    for (const uint8_t address : mt6893_i2c::kAmplifiers) {
        const uint8_t off[2] = {mt6893_i2c::kAmplifierControl, 0u};
        uint8_t before = 0u, after = 0xFFu;
        bool ok = false;
        for (uint32_t attempt = 0u; attempt < 3u && !ok && bus.ready(); ++attempt) {
            const bool read = bus.read(address, off[0], &before, 1u);
            ok = bus.write(address, off, sizeof(off)) && bus.read(address, off[0], &after, 1u) && after == 0u;
            if (ok && (!read || before != 0u))
                klog("[MT6893-SAFETY] amplifier %#x was on (%#x), now off\n", address, before);
        }
        if (!ok) klog("[MT6893-SAFETY] AMPLIFIER %#x NOT CONFIRMED OFF (%#x)\n", address, after);
        all = all && ok;
    }
    if (!all) set_confirmed(false); /* the watching thread tries again */
    return all;
}

void start() noexcept {
    if (!know_start() && !has_node("/arm-io/mt6893-safety-sim")) return;
    g.mode = argument("malum_safety", 1u);
    g.sim = argument("malum_safety_sim", kSimNone);
    const uint32_t sim_s = argument("malum_safety_sim_s", kSimAtS);
    g.sim_at_ms = 1000u * (sim_s < kSimLatestS ? sim_s : kSimLatestS);
    g.charger2 = -2;
    g.fan_max = kDutyFull;
    const uint32_t percent = argument("malum_fan_max", 100u);
    if (percent < 100u) {
        g.fan_max = kDutyFull * (percent < 30u ? 30u : percent) / 100u;
        klog("[MT6893-SAFETY] TEST ONLY: the fan never runs faster than %u/255, whatever happens\n",
             g.fan_max);
    }
    const uint32_t busy = argument("malum_fan_busy", 0u);
    /* With a lower limit of its own (pack.py --safety night), the fan stays at that, as before. */
    g.fan_busy = g.fan_max < kDutyFull ? kDutyFull : busy == 0u ? kBusyDuty : duty_of(busy);
    klog("[MT6893-SAFETY] fan with the clocks up: %u/255 at full load, the whole fan near a limit\n",
         g.fan_busy);
    if (g.real) {
        if (!map_all()) {
            klog("[MT6893-SAFETY] could not map the registers: NO PROTECTION, the fan stays as it is\n");
            return;
        }
        const uint32_t duty = g.mode != 0u ? g.fan_start : kDutyFull;
        klog("[MT6893-SAFETY] fan starts at %u/255: %s\n", duty < g.fan_max ? duty : g.fan_max,
             set_fan(duty) ? "ok" : "FAILED");
        __atomic_store_n(&g.fan_ready, 1u, __ATOMIC_RELEASE);
        g.fan_repairs = 0u;
        if (g.cold) set_up_sensors();
        if (g.no_linux) mt6893_i2c::set_up_buses(); /* the amplifiers must go off whatever the sensors do */
        set_confirmed(amplifiers_off(500u, false));
        klog("[MT6893-SAFETY] speaker amplifiers: %s\n", g.amplifiers_done ? "off" : "trying again later");
        mt6893_i2c::show_speeds();
    }
    if (g.mode == 0u) {
        klog("[MT6893-SAFETY] off (malum_safety=0): NO PROTECTION, the fan stays at full speed\n");
        return;
    }
    if (g.log.map(kLogPhys, kBlock) && g.log.rd64(RL_WDT_PA) != 0u) g.run_end = g.log.rd64(RL_LAST);
    hold_watchdog(2u * kHoldS);
    klog("[MT6893-SAFETY] watching%s%s\n", g.mode == 2u ? ", never powering off" : "",
         g.sim != kSimNone ? ", WITH A SIMULATED FAULT" : "");
    if (!kpi_IOCreateThread(watch, nullptr)) klog("[MT6893-SAFETY] no thread: the watchdog will reset\n");
}

} // namespace malum::mt6893_safety
