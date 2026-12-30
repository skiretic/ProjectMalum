// SPDX-License-Identifier: MIT
#pragma once
/* Host-testable power, clock and supply control of the MT6893's Mali-G77 (mt6893_gpu.cpp).
 *
 * The kernel is started from Linux with kexec. Linux leaves the GPU powered at whatever clock it last used, or off if
 * its driver never ran, so everything is read first and both cases end in the same operating point: 350 MHz at
 * 600 mV, SRAM at 750 mV. From there Power::to_step() changes between the points of kSteps.
 *
 * Hardware facts from Linux (GPL-2.0): drivers/clk/mediatek/clk-mt6893-pg.c (its GPU islands begun by CtaNgH),
 * clk-mt6893-{topckgen,apmixedsys,infra_ao}.c and clk-pll.c, drivers/gpu/drm/panfrost/panfrost_device.c,
 * drivers/spmi/spmi-mtk-pmif.c, drivers/soc/mediatek/mtk-pmic-wrap.c, the mt6315 and mt6359 drivers in
 * drivers/regulator, and the MT6893 device tree; the order of the islands, bus protection, MFG configuration and time stamp
 * from the vendor's kernel (GPL-2.0); the operating point and the state after Linux from measurements on the device.
 * island_on(), release_bus() and configure() follow these sources step by step. To be rewritten from the facts alone.
 *
 * The order in which the supplies go on, the GPU's before its SRAM's, is the one in that panfrost_device.c. Another
 * vendor's MT6893 kernel switches the SRAM's on first. Not tried here: both were on already at every start in our logs.
 */

#include <stddef.h>
#include <stdint.h>

namespace malum::mt6893_gpu {

enum class Block : uint8_t { Spm, Infra, Topckgen, Apmixed, Spmi, Mfg, Count };
inline constexpr uint64_t kBlockPhys[] = {0x10006000, 0x10001000, 0x10000000,
                                          0x1000C000, 0x10027000, 0x13FBF000};
inline constexpr size_t kBlockBytes = 0x1000;
static_assert(sizeof(kBlockPhys) / sizeof(kBlockPhys[0]) == static_cast<size_t>(Block::Count));

/* SPM: seven islands, MFG0 to MFG6. Each needs the ones before it. */
inline constexpr uint32_t kIslands = 7;
inline constexpr uint32_t kSpmUnlock = 0x000, kSpmUnlockValue = 0xB16u << 16 | 1;
inline constexpr uint32_t kSpmStatus = 0x16C, kSpmStatus2 = 0x170;
inline constexpr uint32_t kIslandStatus = 0x7Fu << 2; /* in both status registers */
inline constexpr uint32_t island_control(uint32_t island) noexcept {
    return 0x308 + 4 * island;
}
inline constexpr uint32_t kIslandReset = 1u << 0; /* 1: running */
inline constexpr uint32_t kIslandIsolated = 1u << 1, kIslandOn = 3u << 2, kIslandClockOff = 1u << 4,
                          kIslandSramOff = 1u << 8;

/* infracfg_ao: bus protection in front of MFG1. While a bit is set, an access from or to the GPU never ends. */
struct Protection {
    uint32_t enable, clear, bits;
};
inline constexpr Protection kProtection[] = {{0x220, 0x2A4, 3u << 21},
                                             {0x710, 0x718, 1u << 7},
                                             {0xBB4, 0xBBC, 5u << 17},
                                             {0x250, 0x2AC, 7u << 19},
                                             {0x710, 0x718, 3u << 5}};
inline constexpr uint32_t kPmicGateStatus = 0x90, kPmicGates = 3u << 0; /* 1: stopped. Both PMIC buses */

/* topckgen */
inline constexpr uint32_t kGpuMux = 0x060, kGpuMuxSet = 0x064, kGpuMuxClear = 0x068;
inline constexpr uint32_t kGpuMuxField = 3u << 8, kGpuMuxPll = 1u << 8; /* input 0: 26 MHz */
inline constexpr uint32_t kGpuMuxGate = 1u << 15;
inline constexpr uint32_t kMuxUpdate = 0x004, kGpuMuxUpdate = 1u << 21;
inline constexpr uint32_t kPwrapMux = 0x090, kPwrapMuxGate = 1u << 15;
inline constexpr uint32_t kSpmiMux = 0x110, kSpmiMuxGate = 1u << 7;

/* apmixedsys: MFGPLL = 26 MHz * pcw / 2^14 / 2^divider */
inline constexpr uint32_t kPllEnable = 0x268, kPllRate = 0x26C, kPllPower = 0x274;
inline constexpr uint32_t kPllOn = 1u << 0, kPllPowered = 1u << 0, kPllIsolated = 1u << 1;
inline constexpr uint32_t kPllChange = 1u << 31, kPllRateMask = 7u << 24 | 0x3FFFFF;
inline constexpr uint32_t pll_khz(uint32_t rate) noexcept {
    return static_cast<uint32_t>((uint64_t{26000} * (rate & 0x3FFFFF) >> 14) >> (rate >> 24 & 7));
}
inline constexpr uint32_t pll_rate(uint32_t khz, uint32_t divider) noexcept {
    return divider << 24 | static_cast<uint32_t>(((uint64_t{khz} << (14 + divider)) + 13000) / 26000);
}

/* MFG configuration, next to the GPU: only with the first two islands on. */
inline constexpr uint32_t kMfgGateStatus = 0x000, kMfgGateRun = 0x008, kMfgGate = 1u << 0;
inline constexpr uint32_t kMfgAsync = 0x020, kMfgAsync1 = 0x024, kMfgAsync3 = 0x02C, kMfgGlobal = 0x0B0,
                          kMfgQChannel = 0x0B4, kMfgTimestamp = 0x130;

/* The software channel of the SPMI bus to the MT6315. Channel 2 belongs to the application processor; other channels to
 * its power firmware. The MT6359 behind the PMIC wrapper is reached through mt6893_pmic.hpp. */
inline constexpr uint32_t kPmicCommand = 0xC80, kPmicWriteData = 0xC84, kPmicReadData = 0xC94,
                          kPmicDone = 0xCA4, kPmicState = 0xCA8;
inline constexpr uint32_t kPmicWrite = 1u << 29;
inline constexpr uint32_t pmic_state(uint32_t reg) noexcept {
    return reg >> 1 & 7;
}
inline constexpr uint32_t kPmicIdle = 0, kPmicHasData = 6;

inline constexpr uint32_t kGpuPmicPrefix = 3u << 30 | 7u << 24; /* address 7, one byte, extended long */

/* MT6315 number 7: output 1 supplies the GPU and nothing else, output 3 the Cortex-A55 cluster and the CPU bus. */
inline constexpr uint32_t kGpuPmicEnable = 0x1440, kGpuPmicVoltage = 0x1449, kGpuPmicActual = 0x1499,
                          kGpuPmicStatus = 0x149D;
inline constexpr uint32_t kGpuSupplyOn = 1u << 0, kCpuSupplyOn = 1u << 2;
inline constexpr uint32_t gpu_supply_uv(uint32_t code) noexcept {
    return code * 6250;
}
/* MT6359P: LDO vsram_others */
inline constexpr uint32_t kMainPmicId = 0x0008,
                          kMainPmicIdP = 0x5930; /* or later; older ones have other addresses */
inline constexpr uint32_t kSramVoltage = 0x1B48, kSramEnable = 0x1F08, kSramStatus = 0x1F0C;
inline constexpr uint32_t kSramVoltageMask = 0x7F, kSramOn = 1u << 0;
inline constexpr uint32_t sram_supply_uv(uint32_t code) noexcept {
    return 500000 + (code & kSramVoltageMask) * 6250;
}

inline constexpr uint32_t kGpuKhz = 350000, kGpuUv = 600000, kSramUv = 750000;
inline constexpr uint32_t kGpuCode = kGpuUv / 6250, kSramCode = (kSramUv - 500000) / 6250;
inline constexpr uint32_t kGpuRate = pll_rate(kGpuKhz, 3);
static_assert(gpu_supply_uv(kGpuCode) == kGpuUv && sram_supply_uv(kSramCode) == kSramUv);
static_assert(pll_khz(kGpuRate) >= kGpuKhz - 10 && pll_khz(kGpuRate) <= kGpuKhz);

/* The operating points that Linux used on this device: the vendor's table, each with the higher of its two voltages for this
 * chip. 836 MHz is the vendor's limit for it. The SRAM supply stays at 750 mV in all of them. Never add a faster one: above
 * 848 MHz the PLL does not take the rate. The divider keeps the PLL itself above 1500 MHz. The rate is rounded down. */
struct Step {
    uint32_t khz, uv, divider;
    constexpr uint32_t code() const noexcept { return uv / 6250; }
    constexpr uint32_t rate() const noexcept {
        return khz == kGpuKhz
                   ? kGpuRate
                   : divider << 24 | static_cast<uint32_t>((uint64_t{khz} << (14 + divider)) / 26000);
    }
};
inline constexpr Step kSteps[] = {{kGpuKhz, kGpuUv, 3}, {390000, 606250, 2}, {451000, 618750, 2},
                                  {492000, 625000, 2},  {553000, 631250, 2}, {614000, 643750, 2},
                                  {675000, 650000, 2},  {715000, 675000, 2}, {755000, 700000, 1},
                                  {795000, 725000, 1},  {836000, 750000, 1}};
inline constexpr uint32_t kStepCount = sizeof(kSteps) / sizeof(kSteps[0]);
constexpr bool steps_are_right() noexcept {
    for (uint32_t i = 0; i < kStepCount; ++i) {
        const Step &s = kSteps[i];
        const uint32_t vco = s.khz << s.divider;
        if (s.khz > 836000 || s.uv > 750000 || s.uv % 6250 || vco < 1500000 || vco > 3800000) return false;
        if (i && (s.khz <= kSteps[i - 1].khz || s.uv <= kSteps[i - 1].uv ||
                  (uint64_t{26000} * (s.rate() & 0x3FFFFF)) > uint64_t{vco} << 14))
            return false;
        if (pll_khz(s.rate()) > s.khz || pll_khz(s.rate()) + 10 < s.khz) return false;
    }
    return true;
}
static_assert(steps_are_right());

enum class Fault : uint8_t {
    None,
    PmicClock,    /* a PMIC bus has no clock: not touched */
    PmicTimeout,  /* a PMIC bus did not answer */
    PmicMismatch, /* implausible or unchanged PMIC registers */
    Supplies,     /* islands are on although a supply reads as off, or the supplies are out of range */
    Mux,
    Pll,
    Island,
    Protection
};
inline constexpr const char *name(Fault fault) noexcept {
    constexpr const char *kNames[] = {"none",
                                      "PMIC bus without clock",
                                      "PMIC bus timeout",
                                      "PMIC readback",
                                      "supplies",
                                      "clock multiplexer",
                                      "PLL",
                                      "power island",
                                      "bus protection"};
    return kNames[static_cast<uint8_t>(fault)];
}

struct State {
    uint32_t status, status2, island[kIslands];
    uint32_t protection[sizeof(kProtection) / sizeof(kProtection[0])]; /* the bits that are still set */
    uint32_t mux, pll_enable, pll_rate, pll_power;
    Fault pmic; /* None: the values below are valid */
    uint32_t gpu_enable, gpu_code, gpu_actual, gpu_status;
    uint32_t main_id, sram_enable, sram_code, sram_status;

    uint32_t islands_on() const noexcept { return (status & status2 & kIslandStatus) >> 2; }
    bool all_on() const noexcept { return islands_on() == kIslandStatus >> 2; }
    bool any_on() const noexcept { return ((status | status2) & kIslandStatus) != 0; }
    bool on_pll() const noexcept { return (mux & kGpuMuxField) == kGpuMuxPll; }
    bool pll_runs() const noexcept {
        return (pll_enable & kPllOn) && (pll_power & (kPllPowered | kPllIsolated)) == kPllPowered;
    }
    bool gpu_supplied() const noexcept { return (gpu_enable & kGpuSupplyOn) && (gpu_status & 1); }
    bool sram_supplied() const noexcept { return (sram_enable & kSramOn) && (sram_status & 1); }
};

/* Bus: uint32_t rd(Block, uint32_t), void wr(Block, uint32_t, uint32_t), void delay_us(uint32_t), and for the MT6359
 * bool main_read(uint32_t reg, uint32_t &value) and bool main_update(uint32_t reg, uint32_t expected, uint32_t mask,
 * uint32_t bits), which writes only if the register still reads as `expected`. Not reentrant, and nothing else in macOS may use channel 2 of the SPMI bus at the same time. */
template <class Bus> class Power {
  public:
    explicit Power(Bus &bus) noexcept : bus_(bus) {}

    /* Reads only, except that reading a PMIC register is a command on its bus. */
    State read_state() noexcept {
        State s{};
        s.status = bus_.rd(Block::Spm, kSpmStatus);
        s.status2 = bus_.rd(Block::Spm, kSpmStatus2);
        for (uint32_t i = 0; i < kIslands; ++i)
            s.island[i] = bus_.rd(Block::Spm, island_control(i));
        for (size_t i = 0; i < kProtections; ++i)
            s.protection[i] = bus_.rd(Block::Infra, kProtection[i].enable) & kProtection[i].bits;
        s.mux = bus_.rd(Block::Topckgen, kGpuMux);
        s.pll_enable = bus_.rd(Block::Apmixed, kPllEnable);
        s.pll_rate = bus_.rd(Block::Apmixed, kPllRate);
        s.pll_power = bus_.rd(Block::Apmixed, kPllPower);
        s.pmic = read_supplies(s);
        return s;
    }

    /* From any state that Linux or the bootloader leaves to the operating point. On a failure nothing more is
     * written; what is on stays on, at a clock that its supply carries. */
    Fault on(const State &before) noexcept {
        if (before.pmic != Fault::None) return before.pmic;
        if (before.any_on() && !(before.gpu_supplied() && before.sram_supplied())) return Fault::Supplies;
        /* 26 MHz while supplies and PLL change: right at any voltage, and the PLL never stops under a powered GPU. */
        Fault f = select_clock(0);
        if (f == Fault::None) f = set_supplies(before);
        if (f == Fault::None) f = set_pll();
        for (uint32_t i = 0; f == Fault::None && i < kIslands; ++i)
            f = island_on(i);
        if (f == Fault::None) f = select_clock(kGpuMuxPll);
        if (f == Fault::None) configure();
        return f;
    }

    /* From one of kSteps to another while the GPU works: supply up before the clock, clock down before the supply. The PLL is
     * never stopped; the GPU runs from 26 MHz while it changes. `locked(f)` runs f where nobody resets the GPU and nothing
     * interrupts, for about 70 us; the supplies take longer and are changed outside of it. Everything is read back before the
     * next part relies on it. On a failure nothing more is written, and what runs is a clock that the supply carries. */
    template <class Locked> Fault to_step(uint32_t from, uint32_t to, Locked locked) noexcept {
        if (from >= kStepCount || to >= kStepCount) return Fault::Supplies;
        if (Fault f = check_step(from); f != Fault::None || from == to) return f;
        if (to > from)
            if (Fault f = change_gpu_supply(kSteps[from], kSteps[to]); f != Fault::None) return f;
        if (Fault f = locked([&] { return retune(kSteps[from], kSteps[to]); }); f != Fault::None) return f;
        if (to < from)
            if (Fault f = change_gpu_supply(kSteps[from], kSteps[to]); f != Fault::None) return f;
        return check_step(to);
    }
    /* After a failure of to_step(), wherever it stopped: 350 MHz, which every supply of kSteps carries. The supplies stay as they are,
     * so that a PMIC that does not answer cannot hold this up. If the PLL does not take it, the GPU stays at 26 MHz. */
    template <class Locked> Fault fall_back(Locked locked) noexcept {
        return locked([&] {
            if (Fault f = select_clock(0); f != Fault::None) return f;
            const uint32_t old = bus_.rd(Block::Apmixed, kPllRate);
            bus_.wr(Block::Apmixed, kPllRate, (old & ~kPllRateMask) | kSteps[0].rate() | kPllChange);
            bus_.delay_us(50);
            return pll_is(kSteps[0].rate()) ? select_clock(kGpuMuxPll) : Fault::Pll;
        });
    }
    /* Reads only: are clock and supplies those of this step? */
    Fault check_step(uint32_t step) noexcept {
        State now{};
        if (Fault f = read_supplies(now); f != Fault::None) return f;
        if (!now.gpu_supplied() || !now.sram_supplied() || now.gpu_code != kSteps[step].code() ||
            now.gpu_actual != kSteps[step].code() || (now.sram_code & kSramVoltageMask) != kSramCode)
            return Fault::Supplies;
        if ((bus_.rd(Block::Topckgen, kGpuMux) & (kGpuMuxField | kGpuMuxGate)) != kGpuMuxPll)
            return Fault::Mux;
        return pll_is(kSteps[step].rate()) ? Fault::None : Fault::Pll;
    }

    bool gpu_accessible() noexcept {
        return (bus_.rd(Block::Spm, kSpmStatus) & bus_.rd(Block::Spm, kSpmStatus2) & kIslandStatus) ==
               kIslandStatus;
    }

  private:
    static constexpr size_t kProtections = sizeof(kProtection) / sizeof(kProtection[0]);

    template <class Pred> bool wait(uint32_t timeout_us, Pred pred) noexcept {
        for (uint32_t t = 0;; t += 2) {
            if (pred()) return true;
            if (t >= timeout_us) return false;
            bus_.delay_us(2);
        }
    }

    bool pmic_idle() noexcept {
        const auto idle = [&] { return pmic_state(bus_.rd(Block::Spmi, kPmicState)) == kPmicIdle; };
        if (wait(10000, idle)) return true;
        /* Linux was stopped between a read and its acknowledgement. */
        if (pmic_state(bus_.rd(Block::Spmi, kPmicState)) != kPmicHasData) return false;
        bus_.wr(Block::Spmi, kPmicDone, 1);
        return wait(10000, idle);
    }
    enum class Chip : uint8_t { Gpu, Main };
    Fault pmic_read(Chip chip, uint32_t reg, uint32_t &value) noexcept {
        if (chip == Chip::Main) return bus_.main_read(reg, value) ? Fault::None : Fault::PmicTimeout;
        if (!pmic_idle()) return Fault::PmicTimeout;
        bus_.wr(Block::Spmi, kPmicCommand, kGpuPmicPrefix | reg);
        if (!wait(10000, [&] { return pmic_state(bus_.rd(Block::Spmi, kPmicState)) == kPmicHasData; }))
            return Fault::PmicTimeout;
        value = bus_.rd(Block::Spmi, kPmicReadData) & 0xFF;
        bus_.wr(Block::Spmi, kPmicDone, 1);
        return Fault::None;
    }
    /* Changes the bits of `mask`, and checks that the register took them. `known` is its value in read_state(), which
     * has been checked: nothing is written unless it reads the same again. A register of the MT6315 also switches the
     * supply of the CPUs that run this, so one wrong answer must not be written back. */
    Fault pmic_change(Chip chip, uint32_t reg, uint32_t known, uint32_t mask, uint32_t bits) noexcept {
        uint32_t old = 0, now = 0;
        if (Fault f = pmic_read(chip, reg, old); f != Fault::None) return f;
        if (old != known) return Fault::PmicMismatch;
        if (reg == kGpuPmicEnable && !(old & kCpuSupplyOn)) return Fault::PmicMismatch;
        const uint32_t wanted = (old & ~mask) | bits;
        if (old == wanted) return Fault::None;
        if (chip == Chip::Main) {
            if (!bus_.main_update(reg, old, mask, bits)) return Fault::PmicTimeout;
        } else {
            if (!pmic_idle()) return Fault::PmicTimeout;
            bus_.wr(Block::Spmi, kPmicWriteData, wanted);
            bus_.wr(Block::Spmi, kPmicCommand, kGpuPmicPrefix | kPmicWrite | reg);
        }
        if (Fault f = pmic_read(chip, reg, now); f != Fault::None) return f;
        return now == wanted ? Fault::None : Fault::PmicMismatch;
    }

    Fault read_supplies(State &s) noexcept {
        if ((bus_.rd(Block::Infra, kPmicGateStatus) & kPmicGates) ||
            (bus_.rd(Block::Topckgen, kPwrapMux) & kPwrapMuxGate) ||
            (bus_.rd(Block::Topckgen, kSpmiMux) & kSpmiMuxGate))
            return Fault::PmicClock;
        const struct {
            Chip chip;
            uint32_t reg;
            uint32_t &value;
        } reads[] = {{Chip::Gpu, kGpuPmicEnable, s.gpu_enable}, {Chip::Gpu, kGpuPmicVoltage, s.gpu_code},
                     {Chip::Gpu, kGpuPmicActual, s.gpu_actual}, {Chip::Gpu, kGpuPmicStatus, s.gpu_status},
                     {Chip::Main, kMainPmicId, s.main_id},      {Chip::Main, kSramEnable, s.sram_enable},
                     {Chip::Main, kSramVoltage, s.sram_code},   {Chip::Main, kSramStatus, s.sram_status}};
        for (const auto &r : reads)
            if (Fault f = pmic_read(r.chip, r.reg, r.value); f != Fault::None) return f;
        /* This code runs on what output 3 supplies. If it reads as off, the answers are not from that chip. */
        if (!(s.gpu_enable & kCpuSupplyOn) || s.main_id < kMainPmicIdP || s.main_id == 0xFFFF)
            return Fault::PmicMismatch;
        return Fault::None;
    }

    /* SRAM minus GPU supply must stay within -100 to 300 mV while both are on. */
    Fault set_supplies(const State &s) noexcept {
        if (Fault f = change_supplies(s); f != Fault::None) return f;
        /* Everything again before a clock or an island relies on it. */
        State now{};
        if (Fault f = read_supplies(now); f != Fault::None) return f;
        return now.gpu_supplied() && now.sram_supplied() && now.gpu_code == kGpuCode &&
                       (now.sram_code & kSramVoltageMask) == kSramCode
                   ? Fault::None
                   : Fault::Supplies;
    }
    Fault change_supplies(const State &s) noexcept {
        const auto gpu = [&] {
            return settle(pmic_change(Chip::Gpu, kGpuPmicVoltage, s.gpu_code, 0xFF, kGpuCode));
        };
        const auto sram = [&] {
            return settle(pmic_change(Chip::Main, kSramVoltage, s.sram_code, kSramVoltageMask, kSramCode));
        };
        const uint32_t gpu_uv = gpu_supply_uv(s.gpu_code), sram_uv = sram_supply_uv(s.sram_code);
        if (s.gpu_supplied() && s.sram_supplied()) {
            if (gpu_uv < 550000 || gpu_uv > 900000 || sram_uv < kSramUv || sram_uv > 900000)
                return Fault::Supplies;
            if (Fault f = gpu(); f != Fault::None) return f;
            return sram();
        }
        if (Fault f = gpu(); f != Fault::None) return f;
        if (Fault f = sram(); f != Fault::None) return f;
        if (Fault f = pmic_change(Chip::Gpu, kGpuPmicEnable, s.gpu_enable, kGpuSupplyOn, kGpuSupplyOn);
            f != Fault::None)
            return f;
        if (Fault f = supply_up(Chip::Gpu, kGpuPmicStatus); f != Fault::None) return f;
        if (Fault f = pmic_change(Chip::Main, kSramEnable, s.sram_enable, kSramOn, kSramOn); f != Fault::None)
            return f;
        return supply_up(Chip::Main, kSramStatus);
    }
    Fault settle(Fault f) noexcept {
        bus_.delay_us(200);
        return f;
    }
    Fault supply_up(Chip chip, uint32_t reg) noexcept {
        for (uint32_t tries = 0; tries < 20; ++tries) {
            uint32_t value = 0;
            bus_.delay_us(200);
            if (Fault f = pmic_read(chip, reg, value); f != Fault::None) return f;
            if (value & 1) return Fault::None;
        }
        return Fault::Supplies;
    }

    Fault select_clock(uint32_t input) noexcept {
        bus_.wr(Block::Topckgen, kGpuMuxClear, kGpuMuxField | kGpuMuxGate);
        if (input) bus_.wr(Block::Topckgen, kGpuMuxSet, input);
        bus_.wr(Block::Topckgen, kMuxUpdate, kGpuMuxUpdate);
        bus_.delay_us(10);
        const uint32_t now = bus_.rd(Block::Topckgen, kGpuMux);
        return (now & (kGpuMuxField | kGpuMuxGate)) == input ? Fault::None : Fault::Mux;
    }

    bool pll_is(uint32_t rate) noexcept {
        return (bus_.rd(Block::Apmixed, kPllRate) & kPllRateMask) == rate &&
               (bus_.rd(Block::Apmixed, kPllEnable) & kPllOn) &&
               (bus_.rd(Block::Apmixed, kPllPower) & (kPllPowered | kPllIsolated)) == kPllPowered;
    }
    Fault change_gpu_supply(const Step &from, const Step &to) noexcept {
        if (Fault f = pmic_change(Chip::Gpu, kGpuPmicVoltage, from.code(), 0xFF, to.code()); f != Fault::None)
            return f;
        State now{};
        for (uint32_t tries = 0; tries < 10; ++tries) { /* 21 us for the largest step up, 39 us down */
            bus_.delay_us(100);
            if (Fault f = read_supplies(now); f != Fault::None) return f;
            if (now.gpu_actual == to.code()) break;
        }
        return now.gpu_supplied() && now.sram_supplied() && now.gpu_code == to.code() &&
                       now.gpu_actual == to.code()
                   ? Fault::None
                   : Fault::Supplies;
    }
    /* The supply carries both rates. If the PLL does not take the new one, the GPU goes back to it only at a rate that is
     * known to be one of the two; otherwise it stays at 26 MHz. */
    Fault retune(const Step &from, const Step &to) noexcept {
        if (!pll_is(from.rate())) return Fault::Pll;
        if (Fault f = select_clock(0); f != Fault::None) return f;
        const uint32_t old = bus_.rd(Block::Apmixed, kPllRate);
        bus_.wr(Block::Apmixed, kPllRate, (old & ~kPllRateMask) | to.rate() | kPllChange);
        bus_.delay_us(50);
        const bool taken = pll_is(to.rate());
        if (!taken && !pll_is(from.rate())) return Fault::Pll;
        const Fault f = select_clock(kGpuMuxPll);
        return taken ? f : Fault::Pll;
    }

    Fault set_pll() noexcept {
        const auto change = [&](uint32_t reg, uint32_t clear, uint32_t set) {
            const uint32_t old = bus_.rd(Block::Apmixed, reg);
            bus_.wr(Block::Apmixed, reg, (old & ~clear) | set);
        };
        change(kPllPower, 0, kPllPowered);
        bus_.delay_us(2);
        change(kPllPower, kPllIsolated, 0);
        bus_.delay_us(2);
        change(kPllRate, kPllRateMask, kGpuRate | kPllChange);
        change(kPllEnable, 0, kPllOn);
        bus_.delay_us(50);
        const bool right = (bus_.rd(Block::Apmixed, kPllRate) & kPllRateMask) == kGpuRate &&
                           (bus_.rd(Block::Apmixed, kPllEnable) & kPllOn);
        return right ? Fault::None : Fault::Pll;
    }

    Fault island_on(uint32_t island) noexcept {
        const uint32_t reg = island_control(island), bit = 1u << (2 + island);
        const auto up = [&] {
            return (bus_.rd(Block::Spm, kSpmStatus) & bus_.rd(Block::Spm, kSpmStatus2) & bit) != 0;
        };
        constexpr uint32_t kOff = kIslandIsolated | kIslandClockOff | kIslandSramOff;
        const uint32_t old = bus_.rd(Block::Spm, reg);
        if (!up() || (old & (kIslandReset | kIslandOn | kOff)) != (kIslandReset | kIslandOn)) {
            bus_.wr(Block::Spm, kSpmUnlock, kSpmUnlockValue);
            bus_.wr(Block::Spm, reg, old | kIslandOn);
            if (!wait(30000, up)) return Fault::Island;
            bus_.wr(Block::Spm, reg, (old | kIslandOn) & ~kOff);
            bus_.wr(Block::Spm, reg, ((old | kIslandOn) & ~kOff) | kIslandReset);
            /* The SRAM's acknowledgement is not known. Linux waits this long, and that works. */
            bus_.delay_us(30000);
            const uint32_t now = bus_.rd(Block::Spm, reg);
            if (!up() || (now & (kIslandReset | kIslandOn | kOff)) != (kIslandReset | kIslandOn))
                return Fault::Island;
        }
        return island == 1 ? release_bus() : Fault::None;
    }

    Fault release_bus() noexcept {
        for (const Protection &p : kProtection)
            if (bus_.rd(Block::Infra, p.enable) & p.bits) bus_.wr(Block::Infra, p.clear, p.bits);
        bus_.delay_us(10);
        for (const Protection &p : kProtection)
            if (bus_.rd(Block::Infra, p.enable) & p.bits) return Fault::Protection;
        return Fault::None;
    }

    void configure() noexcept {
        const auto change = [&](uint32_t reg, uint32_t clear, uint32_t set) {
            const uint32_t old = bus_.rd(Block::Mfg, reg);
            bus_.wr(Block::Mfg, reg, (old & ~clear) | set);
        };
        bus_.wr(Block::Mfg, kMfgGateRun, kMfgGate);
        change(kMfgAsync, 0, 0xFu << 22); /* clock gating of the memory ports */
        change(kMfgAsync3, 0, 0xFu << 12);
        change(kMfgGlobal, 7u << 8 | 1u << 19, 0); /* no free-running clocks */
        change(kMfgQChannel, 0, 1u << 4);
        change(kMfgAsync1, 0, 1u << 0);
        bus_.wr(Block::Mfg, kMfgTimestamp,
                3); /* on, from the system timer; otherwise the GPU's time stamp is 0 */
    }

    Bus &bus_;
};

} // namespace malum::mt6893_gpu
