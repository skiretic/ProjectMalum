// SPDX-License-Identifier: MIT
/* Host test of mt6893_gpu_power.hpp against a model of the clocks, power islands and supplies. The model is written
 * from the same facts as the driver. It checks the order: no access that would hang the bus, no clock that the supply
 * does not carry, and none of the neighbours' bits changed, whatever state was left and whatever fails.
 *
 * Hardware facts: sources in drivers/experimental/mt6893/mt6893_gpu_power.hpp. */
#include <cstdio>
#include <cstdlib>
#include <map>
#include <set>

#include "mt6893_gpu_power.hpp"
#include "mt6893_pmic.hpp"

using namespace malum::mt6893_gpu;

static int g_failures = 0;
#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                             \
            if (++g_failures > 20) std::exit(1);                                                             \
        }                                                                                                    \
    } while (0)

namespace gpu_start = malum::mt6893_gpu_start;
/* SPM's key, and an island's control: running, isolated, two switches, clock stopped, SRAM off, and its answer. */
constexpr uint32_t kKey = 0x000, kRunning = 1u << 0, kIsolated = 1u << 1, kSwitch1 = 1u << 2,
                   kSwitch2 = 1u << 3, kStopped = 1u << 4, kSramOff = 1u << 8, kSramIsOff = 1u << 12,
                   kPllSupplied = 1u << 31;

struct Model {
    std::map<uint32_t, uint32_t> r[static_cast<size_t>(Block::Count)];
    struct Pmic {
        std::map<uint32_t, uint32_t> regs;
        uint32_t state = kPmicIdle, data = 0;
    } gpu, main;
    uint32_t applied_mux = 0; /* what the strobe made of the register */
    uint64_t us = 0;
    unsigned accesses = 0, pmic_writes = 0;
    /* failures */
    unsigned dead_after = ~0u; /* PMIC buses stop answering after this many commands */
    unsigned commands = 0;
    int broken_island = -1;
    int broken_sram = -1;
    uint32_t stuck_setting = 0;
    uint64_t pll_changed = 0;
    unsigned island_writes = 0, pll_writes = 0, bus_writes = 0;
    bool pll_unpowered = false, pll_stuck = false, mux_stuck = false, protection_stuck = false,
         supply_stuck = false;
    std::set<uint32_t> ignored; /* PMIC registers that do not take a write */

    uint32_t &at(Block b, uint32_t reg) { return r[static_cast<size_t>(b)][reg]; }
    bool island(uint32_t i) {
        return (at(Block::Spm, kSpmStatus) & at(Block::Spm, kSpmStatus2)) >> (2 + i) & 1;
    }
    uint64_t now_us() { return us; }
    bool any_island() { return (at(Block::Spm, kSpmStatus) & kIslandStatus) != 0; }
    uint32_t khz() {
        switch (applied_mux >> 8 & 3) {
        case 0:
            return 26000;
        case 1:
            return at(Block::Apmixed, kPllEnable) & 1 ? pll_khz(at(Block::Apmixed, kPllRate)) : 0;
        default:
            return 416000;
        }
    }

    Model() {
        at(Block::Infra, kPmicGateStatus) = 0x100;
        at(Block::Topckgen, kPwrapMux) = 0x300;
        at(Block::Spm, kSpmStatus) = at(Block::Spm, kSpmStatus2) = 0x10380002;
        for (uint32_t i = 0; i < kIslands; ++i)
            at(Block::Spm, island_control(i)) = 0x1112;
        at(Block::Apmixed, kPllRate) = 0;
        at(Block::Apmixed, kPllPower) = kPllIsolated;
        gpu.regs = {
            {kGpuPmicEnable, 0x04}, {kGpuPmicVoltage, 0x78}, {kGpuPmicActual, 0x78}, {kGpuPmicStatus, 0}};
        main.regs = {{kMainPmicId, 0x5930}, {kSramEnable, 0}, {kSramVoltage, 0x28}, {kSramStatus, 0}};
    }
    /* As Linux leaves it with its GPU driver loaded. */
    void running(uint32_t khz, uint32_t divider, uint32_t uv, uint32_t sram = kSramUv) {
        at(Block::Spm, kSpmStatus) = at(Block::Spm, kSpmStatus2) = 0x10380FFE;
        for (uint32_t i = 0; i < kIslands; ++i)
            at(Block::Spm, island_control(i)) = 0xD;
        at(Block::Apmixed, kPllRate) = pll_rate(khz, divider);
        at(Block::Apmixed, kPllPower) = kPllPowered | kPllSupplied;
        at(Block::Apmixed, kPllEnable) = kPllOn;
        at(Block::Topckgen, kGpuMux) = applied_mux = kGpuMuxPll;
        gpu.regs[kGpuPmicEnable] = 5;
        gpu.regs[kGpuPmicVoltage] = gpu.regs[kGpuPmicActual] = uv / 6250;
        gpu.regs[kGpuPmicStatus] = main.regs[kSramStatus] = main.regs[kSramEnable] = 1;
        main.regs[kSramVoltage] = (sram - 500000) / 6250;
    }

    uint32_t others = 0; /* what else is in the registers of the SRAM supply */
    bool contradiction = false; /* the starting state itself is wrong */
    void check() {
        if (contradiction) return;
        CHECK((gpu.regs[kGpuPmicEnable] & ~kGpuSupplyOn) == kCpuSupplyOn); /* the CPUs' supply, and nobody else's bit */
        CHECK((main.regs[kSramVoltage] & ~kSramVoltageMask) == others && (main.regs[kSramEnable] & ~kSramOn) == others);
        const bool g = gpu.regs[kGpuPmicEnable] & 1, s = main.regs[kSramEnable] & 1;
        const int guv = static_cast<int>(gpu_supply_uv(gpu.regs[kGpuPmicVoltage]));
        const int suv = static_cast<int>(sram_supply_uv(main.regs[kSramVoltage]));
        if (g && s) CHECK(suv - guv >= -100000 && suv - guv <= 300000);
        if (!any_island()) return;
        CHECK(g && s);
        CHECK(khz() != 0);
        static constexpr int kPoints[][2] = {{26000, 550000},  {350000, 600000}, {390000, 606250},
                                             {451000, 618750}, {492000, 625000}, {553000, 631250},
                                             {614000, 643750}, {675000, 650000}, {715000, 675000},
                                             {755000, 700000}, {795000, 725000}, {836000, 750000}};
        int needed = 1000000;
        for (int i = 11; i >= 0; --i)
            if (static_cast<int>(khz()) <= kPoints[i][0]) needed = kPoints[i][1];
        CHECK(guv >= needed);
    }
    Pmic *pmic(Block b) { return b == Block::Spmi ? &gpu : nullptr; }
    /* One read of a power chip is answered wrongly. */
    unsigned pmic_reads = 0, bad_read = ~0u;
    uint32_t bad_value = 0;
    uint32_t answer(uint32_t right, uint32_t width) {
        return pmic_reads++ == bad_read ? bad_value & width : right;
    }
    /* mt6893_pmic::Session */
    bool main_read(uint32_t reg, uint32_t &value) {
        CHECK(!(at(Block::Infra, kPmicGateStatus) & 3) && !(at(Block::Topckgen, kPwrapMux) & 1u << 15));
        CHECK(main.regs.count(reg) == 1);
        value = answer(main.regs[reg], 0xFFFF);
        return ++commands <= dead_after;
    }
    bool main_update(uint32_t reg, uint32_t expected, uint32_t mask, uint32_t bits) {
        CHECK(malum::mt6893_pmic::write_allowed(static_cast<uint16_t>(reg), static_cast<uint16_t>(mask),
                                                static_cast<uint16_t>(bits)));
        if (++commands > dead_after || answer(main.regs[reg], 0xFFFF) != expected) return false;
        ++pmic_writes;
        if (!ignored.count(reg)) main.regs[reg] = (main.regs[reg] & ~mask) | bits;
        if (!supply_stuck) main.regs[kSramStatus] = main.regs[kSramEnable] & 1;
        check();
        return true;
    }
    void may_access(Block b, uint32_t reg) {
        ++accesses;
        CHECK(reg < kBlockBytes && reg % 4 == 0);
        if (b == Block::Mfg)
            CHECK(island(0) && island(1) && !(at(Block::Infra, 0x220) & 3u << 21) &&
                  !(at(Block::Infra, 0x250) & 7u << 19) && !(at(Block::Infra, 0x710) & 7u << 5) &&
                  !(at(Block::Infra, 0xBB4) & 5u << 17));
        if (pmic(b)) {
            CHECK(!(at(Block::Infra, kPmicGateStatus) & 3));
            CHECK(!(at(Block::Topckgen, kPwrapMux) & 1u << 15) && !(at(Block::Topckgen, kSpmiMux) & 1u << 7));
        }
    }
    uint32_t rd(Block b, uint32_t reg) {
        may_access(b, reg);
        if (Pmic *p = pmic(b)) {
            if (reg == kPmicState) return p->state << 1 | 1u << 18;
            if (reg == kPmicReadData) return p->state == kPmicHasData ? p->data : 0xBAD;
        }
        return at(b, reg);
    }
    void wr(Block b, uint32_t reg, uint32_t v) {
        may_access(b, reg);
        if (Pmic *p = pmic(b)) {
            if (reg == kPmicDone) {
                CHECK(v == 1 && p->state == kPmicHasData);
                p->state = kPmicIdle;
            } else if (reg == kPmicCommand) {
                CHECK(p->state == kPmicIdle);
                CHECK((v & ~(kPmicWrite | 0xFFFF)) == (3u << 30 | 7u << 24));
                const uint32_t a = v & 0xFFFF;
                CHECK(p->regs.count(a) == 1);
                if (++commands > dead_after) {
                    p->state = 2;
                } else if (v & kPmicWrite) {
                    ++pmic_writes;
                    CHECK(a == kGpuPmicEnable || a == kGpuPmicVoltage);
                    if (!ignored.count(a)) p->regs[a] = at(b, kPmicWriteData);
                    if (!supply_stuck) p->regs[kGpuPmicActual] = p->regs[kGpuPmicVoltage];
                    if (!supply_stuck) gpu.regs[kGpuPmicStatus] = gpu.regs[kGpuPmicEnable] & 1;
                } else {
                    p->data = answer(p->regs[a], 0xFF) | 0xAB0000;
                    p->state = kPmicHasData;
                }
            } else {
                CHECK(reg == kPmicWriteData);
                at(b, reg) = v;
            }
            return check();
        }
        switch (b) {
        case Block::Spm: {
            if (reg == kKey) {
                CHECK(v == 0xB160001);
                at(b, reg) = v;
                return;
            }
            ++island_writes;
            CHECK(at(b, kKey) == 0xB160001);
            const uint32_t i = (reg - island_control(0)) / 4;
            CHECK(reg >= island_control(0) && i < kIslands);
            const uint32_t old = at(b, reg);
            CHECK(!i || island(i - 1));
            /* the supply first, and isolation ends before the reset does */
            if ((v & kRunning) && !(old & kRunning)) CHECK(!(old & (kIsolated | kStopped)));
            if (!(v & kIsolated) && (old & kIsolated)) CHECK(island(i));
            CHECK((v & ~0x11Fu) == (old & ~0x11Fu) && !(v & ~old & (kIsolated | kStopped | kSramOff)) &&
                  !(old & ~v & (kRunning | kSwitch1 | kSwitch2)));
            at(b, reg) = v;
            if (static_cast<int>(i) != broken_island) {
                if (v & kSwitch1) at(b, kSpmStatus) |= 4u << i;
                if (v & kSwitch2) at(b, kSpmStatus2) |= 4u << i;
            }
            /* As on the device on December 30: in reset only island 0 says that its SRAM is on. */
            if (!(v & kSramOff) && ((v & kRunning) || !i) && static_cast<int>(i) != broken_sram)
                at(b, reg) &= ~kSramIsOff;
            break;
        }
        case Block::Infra:
            ++bus_writes;
            for (const auto &p : kProtection)
                if (reg == p.release) {
                    CHECK(island(1) && !(v & ~p.bits));
                    if (!protection_stuck) at(b, p.state) &= ~v;
                }
            break;
        case Block::Topckgen:
            if (reg == kGpuMuxClear)
                at(b, kGpuMux) &= ~v;
            else if (reg == kGpuMuxSet)
                at(b, kGpuMux) |= v;
            else
                CHECK(reg == kMuxUpdate && v == kGpuMuxUpdate);
            if (reg == kMuxUpdate && !mux_stuck) applied_mux = at(b, kGpuMux);
            if (applied_mux == kGpuMuxPll) CHECK(us - pll_changed >= 20 || !pll_writes); /* it has settled */
            if (mux_stuck) at(b, kGpuMux) = applied_mux;
            break;
        case Block::Apmixed:
            CHECK(reg == kPllEnable || reg == kPllRate || reg == kPllPower);
            /* the PLL is not touched while a powered GPU runs from it */
            if (any_island()) CHECK((applied_mux >> 8 & 3) != 1);
            ++pll_writes;
            pll_changed = us;
            if (!(pll_stuck && reg == kPllRate)) at(b, reg) = reg == kPllRate ? v & ~kPllChange : v;
            if (reg == kPllPower && (v & kPllPowered) && !pll_unpowered) at(b, reg) |= kPllSupplied;
            break;
        case Block::Mfg:
            CHECK((applied_mux >> 8 & 3) == 0); /* the slow clock until all of them are made */
            at(b, reg) = reg == stuck_setting ? 0 : v;
            break;
        default:
            at(b, reg) = v;
        }
        check();
    }
    void delay_us(uint32_t n) { us += n; }
};

static Power<Model>::Report g_report;
static Fault bring_up(Model &m) {
    Power<Model> power(m);
    const unsigned writes = m.pmic_writes;
    const State before = power.read_state();
    CHECK(m.pmic_writes == writes);
    g_report = {};
    return power.on(before, g_report);
}

static void check_done(Model &m) {
    CHECK(m.khz() >= kGpuKhz - 10 && m.khz() <= kGpuKhz);
    CHECK(m.gpu.regs[kGpuPmicVoltage] == 0x60 && m.main.regs[kSramVoltage] == 0x28);
    CHECK(m.gpu.regs[kGpuPmicEnable] == 5 && m.main.regs[kSramEnable] == 1);
    CHECK(m.at(Block::Spm, kSpmStatus) ==
          (0x10380002 | kIslandStatus | (m.at(Block::Spm, kSpmStatus) & 0xE00)));
    for (uint32_t i = 0; i < kIslands; ++i)
        CHECK(m.at(Block::Spm, island_control(i)) == 0xD);
    CHECK(m.at(Block::Mfg, 0x130) == 3 && m.at(Block::Mfg, 0x008) == 1 &&
          m.at(Block::Mfg, 0x020) == 0xFu << 22 && m.at(Block::Mfg, 0x024) == 1 &&
          m.at(Block::Mfg, 0x02C) == 0xF000 && m.at(Block::Mfg, 0x0B4) == 0x10);
    CHECK(g_report.pll.fine && g_report.islands.fine && g_report.settings.fine);
    Power<Model> power(m);
    CHECK(power.gpu_accessible());
    CHECK(power.read_state().all_on() && power.read_state().on_pll() && power.read_state().pll_runs());
}

/* What can be left behind: 0 off, 1 to 6 Linux at an operating point, 7 PLL runs but the islands are off. */
static void leave(Model &m, int kind) {
    static constexpr uint32_t kLeft[][3] = {{350000, 3, 600000}, {390000, 2, 606250}, {492000, 2, 625000},
                                            {755000, 1, 700000}, {836000, 1, 750000}, {836000, 1, 800000}};
    if (kind >= 1 && kind <= 6)
        m.running(kLeft[kind - 1][0], kLeft[kind - 1][1], kLeft[kind - 1][2], kind == 6 ? 800000 : kSramUv);
    if (kind == 7) {
        m.at(Block::Apmixed, kPllPower) = kPllPowered | kPllSupplied;
        m.at(Block::Apmixed, kPllEnable) = 1;
        m.at(Block::Topckgen, kGpuMux) = m.applied_mux = kGpuMuxPll | kGpuMuxGate;
    }
}

/* Every change between two steps, and everything that can go wrong in one. */
static void steps() {
    static constexpr uint32_t kLinux[][2] = {{350000, 600000}, {390000, 606250}, {451000, 618750}, {492000, 625000},
                                             {553000, 631250}, {614000, 643750}, {675000, 650000}, {715000, 675000},
                                             {755000, 700000}, {795000, 725000}, {836000, 750000}};
    CHECK(kStepCount == 11);
    CHECK(kSteps[10].rate() == (1u << 24 | 0x1013B1) && kSteps[3].rate() == (2u << 24 | 0x12EC4E)); /* as Linux set them */
    const auto at_step = [](Model &m, uint32_t step) {
        m.running(kSteps[step].khz, kSteps[step].divider, kSteps[step].uv);
        m.at(Block::Apmixed, kPllRate) = kSteps[step].rate();
    };
    unsigned locked = 0;
    const auto falls_back = [](Model &m) {
        const unsigned writes = m.pmic_writes;
        const Fault f = Power<Model>(m).fall_back([](auto g) { return g(); });
        CHECK(m.pmic_writes == writes);
        return f;
    };
    const auto change = [&](Model &m, uint32_t from, uint32_t to) {
        return Power<Model>(m).to_step(from, to, [&](auto f) {
            ++locked;
            const unsigned writes = m.pmic_writes, commands = m.commands;
            const uint64_t us = m.us;
            const Fault result = f();
            CHECK(m.pmic_writes == writes && m.commands == commands && m.us - us <= 100); /* no slow bus with interrupts off */
            return result;
        });
    };
    for (uint32_t from = 0; from < kStepCount; ++from) {
        CHECK(kSteps[from].khz == kLinux[from][0] && kSteps[from].uv == kLinux[from][1]);
        for (uint32_t to = 0; to < kStepCount; ++to) {
            Model m;
            at_step(m, from);
            CHECK(change(m, from, to) == Fault::None);
            CHECK(m.khz() + 10 >= kSteps[to].khz && m.khz() <= kSteps[to].khz);
            CHECK(m.gpu.regs[kGpuPmicVoltage] == kSteps[to].code() && m.main.regs[kSramVoltage] == 0x28);
            CHECK(m.pmic_writes == (from != to));
            /* a wrong idea of where it is changes nothing */
            Model other;
            at_step(other, from);
            if (from != to) CHECK(change(other, to, from) != Fault::None && other.pmic_writes == 0 && other.khz() + 10 >= kSteps[from].khz);
            /* the rate is not taken, the multiplexer is stuck, the supply does not follow */
            for (int fault = 0; fault < 3; ++fault) {
                Model bad;
                at_step(bad, from);
                (fault == 0 ? bad.pll_stuck : fault == 1 ? bad.mux_stuck : bad.supply_stuck) = true;
                const Fault got = change(bad, from, to);
                CHECK(from == to ? got == Fault::None
                                 : got == (fault == 0 ? Fault::Pll : fault == 1 ? Fault::Mux : Fault::Supplies));
                if (from != to && fault < 2) CHECK(bad.khz() + 10 >= kSteps[from].khz && bad.khz() <= kSteps[from].khz);
                if (from != to && fault < 2) { /* still stuck: it says so, and the supply carries what runs */
                    CHECK(falls_back(bad) == (fault == 0 ? Fault::Pll : Fault::Mux) || (fault == 0 && from == 0));
                    CHECK(bad.khz() <= kSteps[from].khz);
                }
                bad.pll_stuck = bad.mux_stuck = false; /* a supply that hangs does not matter */
                CHECK(falls_back(bad) == Fault::None && bad.khz() + 10 >= 350000 && bad.khz() <= 350000);
            }
            for (unsigned n = 0; n < 40; ++n) { /* the buses die */
                Model dead;
                at_step(dead, from);
                dead.dead_after = n;
                const Fault got = change(dead, from, to);
                CHECK(got == Fault::PmicTimeout || (got == Fault::None && n >= 8));
                CHECK(falls_back(dead) == Fault::None && dead.khz() + 10 >= 350000 && dead.khz() <= 350000);
                /* The buses come back: a second try either does all of it or finds that it does not know where it is. */
                Model again;
                at_step(again, from);
                again.dead_after = n;
                if (change(again, from, to) == Fault::None) continue;
                again.dead_after = ~0u;
                if (change(again, from, to) == Fault::None)
                    CHECK(again.khz() + 10 >= kSteps[to].khz && again.gpu.regs[kGpuPmicVoltage] == kSteps[to].code());
                else
                    CHECK(falls_back(again) == Fault::None && again.khz() <= 350000);
            }
            for (unsigned n = 0; n < 40; ++n) /* one wrong answer; Model::check() watches the rest */
                for (uint32_t value : {0u, 1u, 4u, 5u, 0x28u, 0x60u, 0x78u, 0xFFu, 0xFFFFu}) {
                    Model wrong;
                    at_step(wrong, from);
                    wrong.bad_read = n;
                    wrong.bad_value = value;
                    if (change(wrong, from, to) == Fault::None) CHECK(wrong.gpu.regs[kGpuPmicVoltage] == kSteps[to].code());
                    CHECK(wrong.gpu.regs[kGpuPmicEnable] == 5);
                    wrong.bad_read = ~0u;
                    CHECK(falls_back(wrong) == Fault::None && wrong.khz() + 10 >= 350000 && wrong.khz() <= 350000);
                }
        }
    }
    CHECK(locked > 100);
    Model m;
    at_step(m, 0);
    CHECK(change(m, 0, kStepCount) == Fault::Supplies && m.pmic_writes == 0);
}

int main() {
    CHECK(kGpuRate == 0x31AEC4F);
    steps();
    for (int kind = 0; kind < 8; ++kind) {
        Model m;
        leave(m, kind);
        CHECK(bring_up(m) == Fault::None);
        check_done(m);
        const unsigned writes = m.pmic_writes, islands = m.island_writes, plls = m.pll_writes;
        CHECK(kind != 1 || (islands == 0 && plls == 0)); /* all of it was right */
        CHECK(bring_up(m) == Fault::None);               /* again: supplies, islands and PLL are left alone */
        CHECK(m.pmic_writes == writes && m.island_writes == islands && m.pll_writes == plls &&
              m.bus_writes == 0);
        check_done(m);
    }
    { /* as a start left it that waited for island 1's SRAM in reset */
        Model m;
        m.running(350000, 3, 600000);
        m.at(Block::Topckgen, kGpuMux) = m.applied_mux = 0;
        for (uint32_t i = 1; i < kIslands; ++i)
            m.at(Block::Spm, island_control(i)) = i == 1 ? 0x100C : 0x1112;
        m.at(Block::Spm, kSpmStatus) = m.at(Block::Spm, kSpmStatus2) = 0x1038000E;
        CHECK(bring_up(m) == Fault::None);
        check_done(m);
    }
    { /* a read that Linux did not finish, protection left on, two islands on already */
        Model m;
        m.running(492000, 2, 625000);
        m.gpu.state = kPmicHasData;
        for (uint32_t i = 2; i < kIslands; ++i)
            m.at(Block::Spm, island_control(i)) = 0x1112;
        m.at(Block::Spm, kSpmStatus) = m.at(Block::Spm, kSpmStatus2) = 0x1038000E;
        for (const auto &p : kProtection)
            m.at(Block::Infra, p.state) |= p.bits | 1;
        const State shown = Power<Model>(m).read_state();
        for (size_t i = 0; i < 4; ++i)
            CHECK(shown.protection[i] == kProtection[i].bits);
        CHECK(bring_up(m) == Fault::None);
        check_done(m);
        for (const auto &p : kProtection)
            CHECK(m.at(Block::Infra, p.state) == 1);
    }
    const auto fails = [](Fault wanted, auto prepare) {
        for (int kind = 0; kind < 8; ++kind) {
            Model m;
            leave(m, kind);
            prepare(m);
            const Fault got = bring_up(m);
            CHECK(got == wanted || (got == Fault::None && wanted != Fault::PmicClock));
            if (!kind) CHECK(got == wanted);
        }
    };
    fails(Fault::PmicClock, [](Model &m) { m.at(Block::Infra, kPmicGateStatus) |= 2; });
    fails(Fault::PmicClock, [](Model &m) { m.at(Block::Topckgen, kSpmiMux) |= kSpmiMuxGate; });
    fails(Fault::PmicMismatch, [](Model &m) { m.main.regs[kMainPmicId] = 0xFFFF; });
    fails(Fault::PmicMismatch, [](Model &m) { m.main.regs[kMainPmicId] = 0x5910; });
    fails(Fault::PmicMismatch, [](Model &m) { m.ignored = {kGpuPmicVoltage}; });
    fails(Fault::PmicMismatch, [](Model &m) { m.ignored = {kGpuPmicEnable}; });
    fails(Fault::PmicMismatch, [](Model &m) { m.ignored = {kSramEnable}; });
    fails(Fault::Supplies, [](Model &m) { m.supply_stuck = true; });
    fails(Fault::Island, [](Model &m) { m.broken_island = 4; });
    CHECK(!g_report.islands.fine && g_report.islands.failure == gpu_start::Failure::power_switch &&
          g_report.islands.island == 4);
    fails(Fault::Island, [](Model &m) { m.broken_sram = 2; });
    fails(Fault::Pll, [](Model &m) { m.pll_stuck = true; });
    fails(Fault::Pll, [](Model &m) { m.pll_unpowered = true; });
    fails(Fault::Protection, [](Model &m) {
        m.at(Block::Infra, 0xBB4) = 1u << 17;
        m.protection_stuck = true;
    });
    { /* the failure's name for the log */
        Model m;
        m.broken_sram = 2;
        CHECK(bring_up(m) == Fault::Island && g_report.islands.failure == gpu_start::Failure::sram &&
              g_report.islands.island == 2 && m.applied_mux == 0 &&
              m.r[static_cast<size_t>(Block::Mfg)].empty());
    }
    for (int kind = 0; kind < 2;
         ++kind) { /* a setting that does not read back: only said, and the GPU runs */
        Model m;
        leave(m, kind);
        m.stuck_setting = 0x0B4;
        CHECK(bring_up(m) == Fault::None && !g_report.settings.fine && g_report.settings.offset == 0x0B4 &&
              m.at(Block::Mfg, 0x130) == 3 && Power<Model>(m).read_state().on_pll());
    }
    { /* the multiplexer does not leave the PLL: nothing else may change */
        Model m;
        m.running(836000, 1, 750000);
        m.mux_stuck = true;
        CHECK(bring_up(m) == Fault::Mux);
        CHECK(m.pmic_writes == 0 && m.gpu.regs[kGpuPmicVoltage] == 0x78);
    }
    { /* islands on, supply off: the answers cannot be right */
        Model m;
        m.running(350000, 3, 600000);
        m.gpu.regs[kGpuPmicEnable] = 4;
        m.contradiction = true;
        CHECK(bring_up(m) == Fault::Supplies && m.pmic_writes == 0);
    }
    for (int kind = 0; kind < 8; ++kind) /* the PMIC buses die at any point */
        for (unsigned n = 0; n < 40; ++n) {
            Model m;
            leave(m, kind);
            m.dead_after = n;
            const Fault got = bring_up(m);
            CHECK(got == Fault::PmicTimeout || (got == Fault::None && n > 8));
        }
    unsigned survived = 0, refused = 0;
    for (int kind = 0; kind < 8; ++kind) /* any one read of a power chip is wrong: nothing is switched off */
        for (unsigned n = 0; n < 48; ++n)
            for (uint32_t value : {0u, 1u, 4u, 5u, 0x28u, 0x60u, 0x78u, 0xFFu, 0xFFFFu}) {
                Model m;
                leave(m, kind);
                m.others = 0x0A00;
                m.main.regs[kSramVoltage] |= m.others;
                m.main.regs[kSramEnable] |= m.others;
                m.bad_read = n;
                m.bad_value = value;
                if (bring_up(m) != Fault::None) {
                    ++refused;
                    continue;
                }
                ++survived;
                CHECK(m.gpu.regs[kGpuPmicVoltage] == 0x60 && m.gpu.regs[kGpuPmicEnable] == 5);
                CHECK(m.main.regs[kSramVoltage] == 0x0A28 && m.main.regs[kSramEnable] == 0x0A01);
                CHECK(m.khz() >= kGpuKhz - 10 && m.khz() <= kGpuKhz);
            }
    CHECK(refused > 1000 && survived > 100);
    if (!g_failures) std::puts("mt6893_gpu_power: passed");
    return g_failures != 0;
}
