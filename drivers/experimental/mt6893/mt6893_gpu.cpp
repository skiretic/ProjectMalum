// SPDX-License-Identifier: MIT
/* Bring-up of the MT6893's Mali-G77 MC9, in steps that a boot argument selects. Off without it.
 *
 *   malum_gpu=1  print the state that Linux left; reads only
 *   malum_gpu=2  supplies, clock and power islands, then the GPU's ID
 *   malum_gpu=3  reset, L2, cores and tiler on, MMU
 *   malum_gpu=4  jobs that write a value, and the time stamp, polled
 *   malum_gpu=5  the same with interrupts
 *   malum_gpu=6  a page fault and what must still work after it, ten resets with a job after each, and a page fault that
 *                nobody answers, which a reset has to end
 *   malum_gpu=7  the accelerator for WindowServer (mt6893_gpu_client.cpp) in place of the CPU's (mt6893_accel.cpp),
 *                which is published instead if any step fails. Then malum_gpu_clock counts (mt6893_gpu_clock.cpp)
 *
 * Each step includes the ones before it, and the first failure ends the run: the cores are switched off and the
 * interrupts masked. The GPU keeps its power, as under Linux. Needs the node of pack.py --gpu.
 *
 * In QEMU the node names a page of RAM instead, where tests/g77/qemu_gpu.cpp answers register accesses from outside: it
 * is the GPU. There are no supplies and no interrupts, so those steps are left out.
 *
 * Sources of the hardware facts: mt6893_gpu_power.hpp, and for the GPU itself drivers/experimental/mali-g77. */

#include "g77_jm.hpp"
#include "irq_kernel.hpp"
#include "malum_platform.hpp"
#include "mt6893_gpu_checks.hpp"
#include "mt6893_gpu_client.hpp"
#include "mt6893_gpu_clock.hpp"
#include "mt6893_gpu_power.hpp"
#include "mt6893_pmic.hpp"
#include "mt6893_usb_proto.hpp"

/* What <new> would declare. */
inline void *operator new(size_t, void *memory) noexcept {
    return memory;
}

namespace malum::mt6893_accel {
bool register_service() noexcept;
}

namespace malum::mt6893_gpu {
namespace {

constexpr char kNode[] = "/arm-io/mt6893-gpu";
constexpr uint64_t kGpuPhys = 0x13000000;
constexpr size_t kGpuBytes = 0x4000;
constexpr uint32_t kFirstInterrupt = 32 + 362; /* GPU, MMU, jobs */
constexpr uint32_t kInterrupts = 3, kMaxIdle = 1000;
constexpr uint32_t kStatus[kInterrupts] = {0x002C, 0x200C, 0x100C}, kL2Ready = 0x0160;

struct SocBus {
    MmioRegion regions[static_cast<size_t>(Block::Count)];

    bool map() noexcept {
        for (size_t i = 0; i < static_cast<size_t>(Block::Count); ++i)
            if (!regions[i].map(kBlockPhys[i], kBlockBytes)) return false;
        return true;
    }
    uint32_t rd(Block b, uint32_t reg) const noexcept { return regions[static_cast<size_t>(b)].rd32(reg); }
    void wr(Block b, uint32_t reg, uint32_t v) const noexcept {
        regions[static_cast<size_t>(b)].wr32(reg, v);
    }
    bool main_read(uint32_t reg, uint32_t &value) const noexcept {
        uint16_t word = 0;
        if (!mt6893_pmic::Session(1000u).read(static_cast<uint16_t>(reg), word)) return false;
        value = word;
        return true;
    }
    bool main_update(uint32_t reg, uint32_t expected, uint32_t mask, uint32_t bits) const noexcept {
        return mt6893_pmic::Session(1000u).update_from(
            static_cast<uint16_t>(expected), static_cast<uint16_t>(reg), static_cast<uint16_t>(mask),
            static_cast<uint16_t>(bits));
    }
    void delay_us(uint32_t us) const noexcept {
        if (us >= 1000)
            kpi_IOSleep((us + 999) / 1000);
        else
            udelay(us);
    }
    uint64_t now_us() const noexcept { return now_usec(); }
};

struct GpuIo final : g77::Io {
    MmioRegion region;
    bool simulated = false, gone = false;
    uint32_t sequence = 0;
    uint32_t read(uint32_t reg) override { return simulated ? ask(reg, 0) : region.rd32(reg); }
    void write(uint32_t reg, uint32_t value) override {
        if (simulated)
            (void)ask(reg | 1u, value);
        else
            region.wr32(reg, value);
    }
    /* The simulated GPU's page: number of the request, register (bit 0: write), value; number answered, answer. */
    uint32_t ask(uint32_t what, uint32_t value) noexcept {
        if (gone) return 0;
        region.wr32(4, what);
        region.wr32(8, value);
        platform::dsb_sy();
        region.wr32(0, ++sequence);
        for (const uint64_t start = now_usec(); region.rd32(12) != sequence;)
            if (now_usec() - start > 3000000) {
                gone = true;
                return 0;
            }
        platform::dsb_sy();
        return region.rd32(16);
    }
    void delay_us(uint32_t us) override { udelay(us); }
    g77::u64 now_us() override { return now_usec(); }
};

/* Page table pages, uncached. */
struct Tables final : g77::TableMemory {
    platform::UncachedDmaRegion region;
    uint64_t used = 0;

    bool init() noexcept { return region.alloc(64 * 4096); }
    uint64_t alloc() override {
        for (uint32_t i = 0; i < 64; ++i) {
            if (used >> i & 1) continue;
            used |= uint64_t{1} << i;
            const uint64_t pa = region.phys + i * 4096;
            for (uint32_t w = 0; w < 512; ++w)
                const_cast<volatile uint64_t *>(at(pa))[w] = 0;
            platform::dsb_sy();
            return pa;
        }
        return 0;
    }
    void free(uint64_t pa) override { used &= ~(uint64_t{1} << ((pa - region.phys) / 4096)); }
    uint64_t *at(uint64_t pa) override { return region.as<uint64_t>() + (pa - region.phys) / 8; }
    void clean(uint64_t *, size_t) override { platform::dsb_sy(); }
};

struct Env {
    platform::UncachedDmaRegion memory;
    Tables table_memory;
    KernelWait kernel{};
    bool interrupts = false;

    bool init() noexcept { return memory.alloc(kSharedBytes) && table_memory.init() && kernel.init(); }
    volatile uint32_t *shared() const noexcept { return memory.as<volatile uint32_t>(); }
    uint64_t shared_phys() const noexcept { return memory.phys; }
    g77::TableMemory &tables() noexcept { return table_memory; }
    uint64_t now_us() const noexcept { return now_usec(); }
    template <class F> auto locked(F f) noexcept {
        platform::dsb_sy();
        const bool held = kernel.lock();
        const auto result = f();
        kernel.unlock(held);
        return result;
    }
    template <class Pred> bool wait(uint32_t us, Pred pred) noexcept;
    void counts(uint32_t (&c)[3]) const noexcept;
    template <class... Args> void log(const char *format, Args... args) const noexcept {
        klog("[MT6893-GPU] ");
        klog(format, args...);
    }
};

/* Allocated when the driver is turned on: it is larger than the room for static data. */
struct Device {
    SocBus soc;
    GpuIo io;
    Env env;
    struct Relay final : g77::Events {
        g77::Events *to = nullptr;
        void job_finished(g77::Slot slot, uint32_t number, void *cookie, uint32_t status) override {
            to->job_finished(slot, number, cookie, status);
        }
        void mmu_fault(unsigned as, uint32_t status, uint64_t address) override {
            to->mmu_fault(as, status, address);
        }
    } events;
    g77::Gpu gpu{io, events};
    Checks<Env> checks{env, gpu};
    IOService *nubs[kInterrupts] = {};
    uint32_t counts[kInterrupts] = {}, idle[kInterrupts] = {};
    uint32_t step = 0, changing = 0; /* of kSteps; atomic */
    Drains drains{};
    Fault clock_fault = Fault::None; /* the first failed change; for the thread that changes it */
};
Device *g;
bool g_halting = false;

/* quiesce() sets the flag and then looks for the lock, this the other way round: one of the two sees the other. */
bool ready() noexcept {
    if (!g->env.init()) return false;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    return !__atomic_load_n(&g_halting, __ATOMIC_SEQ_CST);
}

void poll_gpu() noexcept {
    if (g->io.read(kStatus[1])) g->gpu.mmu_interrupt();
    g->gpu.job_interrupt();
}

template <class Pred> bool Env::wait(uint32_t us, Pred pred) noexcept {
    const uint64_t start = now_usec();
    for (;;) {
        if (!interrupts)
            (void)locked([] {
                poll_gpu();
                return 0;
            });
        platform::dsb_sy();
        if (pred()) return true;
        if (now_usec() - start >= us) return false;
        if (interrupts)
            kpi_IOSleep(1);
        else
            udelay(5);
    }
}

void on_interrupt(OSObject *, void *context, IOService *nub, int source) noexcept {
    const auto i = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(context));
    if (i >= kInterrupts) return;
    kpi_IOSimpleLockLock(g->env.kernel.simple);
    const uint64_t entered = now_usec();
    __atomic_fetch_add(&g->counts[i], 1, __ATOMIC_RELAXED);
    const bool cause = g->io.read(kStatus[i]) != 0;
    if (cause) {
        g->idle[i] = 0;
        if (i == 0) g->gpu.gpu_interrupt();
        if (i == 1) g->gpu.mmu_interrupt();
        if (i == 2) g->gpu.job_interrupt();
    }
    accelerator_account(entered);
    const bool stuck =
        !cause && ++g->idle[i] >= kMaxIdle; /* not from the GPU: it would keep the core busy for good */
    kpi_IOSimpleLockUnlock(g->env.kernel.simple);
    if (stuck) (void)kpi_IOService_disableInterrupt(nub, source);
    if (cause) accelerator_interrupt(i != 2);
}

void Env::counts(uint32_t (&c)[3]) const noexcept {
    for (uint32_t i = 0; i < kInterrupts; ++i)
        c[i] = __atomic_load_n(&g->counts[i], __ATOMIC_RELAXED);
}

bool start_interrupts() noexcept {
    MmioRegion gicd;
    if (!gicd.map(mt6893_usb::kGicdPhys, 0x10000)) return false;
    for (uint32_t i = 0; i < kInterrupts; ++i) {
        /* AppleARMGICv3 leaves the target as it finds it. */
        gicd.wr32(mt6893_usb::gicd_route(kFirstInterrupt + i), 0);
        g->nubs[i] =
            take_interrupt(kNode, static_cast<int>(i), on_interrupt, reinterpret_cast<void *>(uintptr_t{i}));
        if (!g->nubs[i]) {
            g->env.log("interrupt %u FAILED: IOKit refuses it\n", kFirstInterrupt + i);
            return false;
        }
    }
    g->env.interrupts = true;
    return true;
}
void stop_interrupts() noexcept {
    for (uint32_t i = 0; i < kInterrupts; ++i) {
        if (g->nubs[i]) give_back_interrupt(g->nubs[i], static_cast<int>(i));
        g->nubs[i] = nullptr;
    }
    g->env.interrupts = false;
}
uint32_t count(uint32_t i) noexcept {
    return __atomic_load_n(&g->counts[i], __ATOMIC_RELAXED);
}

void print(const char *when, const State &s) noexcept {
    g->env.log("%s: islands %#x of 0x7f (%#x %#x), controls %#x %#x %#x %#x %#x %#x %#x\n", when,
               s.islands_on(), s.status, s.status2, s.island[0], s.island[1], s.island[2], s.island[3],
               s.island[4], s.island[5], s.island[6]);
    g->env.log("%s: clock input %u%s, PLL %s, %u kHz (%#x %#x %#x), bus protection %#x %#x %#x %#x\n", when,
               s.mux >> 8 & 3, s.mux & kGpuMuxGate ? " (stopped)" : "", s.pll_runs() ? "on" : "off",
               pll_khz(s.pll_rate), s.pll_enable, s.pll_rate, s.pll_power, s.protection[0], s.protection[1],
               s.protection[2], s.protection[3]);
    if (s.pmic != Fault::None) {
        g->env.log("%s: supplies unknown: %s. Raw %#x %#x, ID %#x\n", when, name(s.pmic), s.gpu_enable,
                   s.gpu_code, s.main_id);
        return;
    }
    g->env.log(
        "%s: GPU supply %s %u uV (enable %#x, actual %#x), SRAM supply %s %u uV (enable %#x), PMIC %#x\n",
        when, s.gpu_supplied() ? "on" : "off", gpu_supply_uv(s.gpu_code), s.gpu_enable, s.gpu_actual,
        s.sram_supplied() ? "on" : "off", sram_supply_uv(s.sram_code), s.sram_enable, s.main_id);
}

/* What mt6893_gpu_start.hpp says about a part of the start that failed. */
void print(const char *part, const mt6893_gpu_start::Result &r) noexcept {
    constexpr const char *kFailures[] = {
        "none",           "rate refused", "PLL", "power switch does not close",
        "SRAM stays off", "island",       "bus", "setting does not stay"};
    if (!r.fine)
        g->env.log("%s: %s, island %d, register %#x reads %#x\n", part,
                   kFailures[static_cast<uint8_t>(r.failure)], r.island, r.offset, r.value);
}

/* The number of the last step that passed. */
uint32_t run(uint32_t last) noexcept {
    if (g->io.simulated) {
        if (!ready()) return 0;
        const uint32_t id = g->io.read(0);
        g->env.log("simulated GPU, ID %#x\n", id);
        const bool good = id >> 16 == 0x9080 && g->checks.reset() && g->checks.jobs(16) &&
                          g->checks.fault() && g->checks.jobs(16) && g->checks.reset() && g->checks.jobs(2) &&
                          (last != 6 || g->checks.reset_after_fault());
        return good ? 6 : 0;
    }
    if (!g->soc.map() || !g->io.region.map(kGpuPhys, kGpuBytes) || !ready()) {
        g->env.log("no memory, or macOS is stopping\n");
        return 0;
    }
    Power<SocBus> power(g->soc);
    g->env.log("step 1: reading the state\n");
    const State before = power.read_state();
    print("before", before);
    if (before.pmic != Fault::None) return 0;
    if (last < 2) return 1;

    g->env.log("step 2: %s\n", before.all_on() ? "taking the running GPU over" : "power on");
    Power<SocBus>::Report report;
    const Fault f = power.on(before, report);
    print("after", power.read_state());
    print("PLL", report.pll);
    print("islands", report.islands);
    print("settings", report.settings);
    g->env.log("the longest wait for an island's SRAM: %u us\n", report.islands.sram_us);
    if (f != Fault::None || !power.gpu_accessible()) {
        g->env.log("step 2 FAILED: %s\n", name(f));
        return 1;
    }
    g->env.log("reading the GPU's ID\n");
    const uint32_t id = g->io.read(0);
    g->env.log("GPU ID %#x, L2_READY %#x\n", id, g->io.read(kL2Ready)); /* not 0: Linux had it running */
    if (id >> 16 != 0x9080) return 1;
    if (last < 3) return 2;

    g->env.log("step 3: reset\n");
    if (!g->checks.reset()) return 2;
    if (last < 4) return 3;

    g->env.log("step 4: jobs, polled\n");
    if (!g->checks.jobs(16) || !g->checks.timestamp()) return 3;
    if (last < 5) return 4;

    g->env.log("step 5: jobs with interrupts\n");
    if (!start_interrupts() || !g->checks.jobs(200)) {
        g->env.log("step 5 FAILED after %u job interrupts\n", count(2));
        return 4;
    }
    g->env.log("interrupts: GPU %u, MMU %u, jobs %u for 200 jobs\n", count(0), count(1), count(2));
    if (count(2) < 100) return 4;
    if (last < 6) return 5;

    g->env.log("step 6: page fault\n");
    if (!g->checks.fault() || !g->checks.jobs(16)) return 5;
    for (uint32_t i = 0; i < 10; ++i)
        if (!g->checks.reset() || !g->checks.jobs(2)) return 5;
    if (last == 6 && !g->checks.reset_after_fault()) return 5; /* on purpose, so not at every start */
    g->env.log("interrupts: GPU %u, MMU %u, jobs %u\n", count(0), count(1), count(2));
    return 6;
}

bool g_display = false, g_mapped = false; /* g_mapped: the clock registers can be read */

bool publish() noexcept {
    uint32_t order = 0;
    if (!kpi_PE_parse_boot_argn("malum_gpu_order", &order, sizeof(order))) order = 0;
    if (order) klog("[MT6893-GPU] malum_gpu_order=%u\n", order);
    (void)g->env.locked([order] {
        g->gpu.set_order(order);
        g->gpu.clock_is(kSteps[0].khz);
        return g->gpu.unbind(0);
    });
    uint32_t failures = 0;
    if (!kpi_PE_parse_boot_argn("malum_gpu_failures", &failures, sizeof(failures))) failures = 0;
    uint32_t fault = 0;
    if (!kpi_PE_parse_boot_argn("malum_gpu_desktop_fault", &fault, sizeof(fault))) fault = 0;
    return start_accelerator({&g->gpu, &g->env.kernel, g->env.interrupts, g->io.simulated,
                              g_display ? failures : 1u, !g_display, fault, poll_gpu},
                             g->events.to);
}

void bring_up(void *argument) noexcept {
    const auto last = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(argument));
    const uint32_t passed = run(last);
    __atomic_store_n(&g_mapped, passed >= 2u && !g->io.simulated, __ATOMIC_RELEASE);
    if (last == 7) {
        if (passed == 6 && publish()) {
            g->env.log("result: step 7 of 7 PASSED, %s\n",
                       g_display ? "MalumG77Metal.bundle draws the desktop" : "ready for test programs");
            start_clock(!g_display, g->io.simulated);
            return kpi_IOExitThread();
        }
        if (g_display) (void)mt6893_accel::register_service();
    }
    stop_interrupts();
    if (last >= 3 && passed >= 2)
        (void)g->env.locked([] {
            g->gpu.stop();
            return 0;
        });
    g->env.log("result: step %u of %u %s\n", passed, last,
               passed == last ? "PASSED" : "is the last that passed");
    kpi_IOExitThread();
}

} // namespace

/* True: a thread publishes an accelerator when it is ready, this one's or the CPU's. */
bool start(bool display) noexcept {
    uint32_t last = 0;
    if (!kpi_PE_parse_boot_argn("malum_gpu", &last, sizeof(last)) || last == 0) return false;
    if (last > 7) last = 7;
    g_display = display;
    IORegistryEntry *entry = kpi_IOBSDRegistryEntryForDeviceTree(kNode);
    if (!entry) {
        klog("[MT6893-GPU] off: no device tree node\n");
        return false;
    }
    uint64_t page = 0;
    if (OSObject *property = kpi_IORegistryEntry_copyProperty(entry, "malum-simulated")) {
        if (kpi_OSMetaClassBase_metaCast(property, "OSData") &&
            kpi_OSData_getLength(property) == sizeof(page))
            mem_copy(&page, kpi_OSData_getBytesNoCopy(property), sizeof(page));
        kpi_OSObject_release(property);
    }
    kpi_OSObject_release(reinterpret_cast<const OSObject *>(entry));
    void *memory = kpi_IOMallocData(sizeof(Device));
    if (!memory) {
        klog("[MT6893-GPU] no memory\n");
        return false;
    }
    auto *device = new (memory) Device;
    device->events.to = &device->checks;
    device->io.simulated = page != 0;
    if (page && !device->io.region.map(page, 0x1000)) return false;
    __atomic_store_n(&g, device, __ATOMIC_RELEASE);
    if (!kpi_IOCreateThread(bring_up, reinterpret_cast<void *>(uintptr_t{last}))) {
        klog("[MT6893-GPU] no thread\n");
        return false;
    }
    return last == 7 && display;
}

/* The PLL's, read from it; the GPU runs from nothing else. 0: unknown. */
uint32_t clock_khz() noexcept {
    const Device *device = __atomic_load_n(&g, __ATOMIC_ACQUIRE);
    if (!device || device->io.simulated || !__atomic_load_n(&g_mapped, __ATOMIC_ACQUIRE)) return 0u;
    return pll_khz(device->soc.rd(Block::Apmixed, kPllRate));
}

bool halting() noexcept {
    return __atomic_load_n(&g_halting, __ATOMIC_SEQ_CST);
}
Drains drains() noexcept {
    return g->drains;
}
uint32_t clock_step() noexcept {
    return __atomic_load_n(&g->step, __ATOMIC_ACQUIRE);
}
namespace {
/* malum_gpu_order, ClockWhenIdle: no new job starts, and what is in the hardware ends. False: it takes too long, or macOS stops. */
constexpr uint32_t kDrainMs = 100u;
bool drain() noexcept {
    (void)g->env.locked([] {
        g->gpu.hold(true);
        return 0;
    });
    for (uint32_t ms = 0u; ms < kDrainMs && !halting(); ++ms) {
        if (g->env.locked([] { return g->gpu.idle(); })) return true;
        kpi_IOSleep(1u);
    }
    return false;
}
void go_on() noexcept {
    (void)g->env.locked([] {
        g->gpu.hold(false);
        return 0;
    });
}
} // namespace

/* As in ready(): quiesce() sees `changing`, or this sees that it began. */
Fault set_clock_step(uint32_t step) noexcept {
    if (step >= kStepCount) return Fault::Supplies;
    __atomic_store_n(&g->changing, 1u, __ATOMIC_SEQ_CST);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    Fault &f = g->clock_fault;
    if (!halting() && f == Fault::None) {
        const auto locked = [](auto change) { return g->env.locked(change); };
        Power<SocBus> power(g->soc);
        const uint32_t from = clock_step();
        const auto change = [&](bool again) -> Fault {
            const uint64_t held = now_usec();
            const bool when_idle = g->gpu.order() & g77::ClockWhenIdle && from != step,
                       idle = when_idle && drain();
            Fault result = Fault::None;
            /* Later, then. Down it goes in any case, as it may be hot, and after a failure, as it is not known what has changed. */
            if (when_idle && !idle && step > from && !again)
                step = from;
            else if (!g->io.simulated)
                result = power.to_step(from, step, [step, from](auto part) {
                    return g->env.locked([&] {
                        const Fault done = part();
                        if (step != from) g->gpu.clock_is(done == Fault::None ? kSteps[step].khz : 0u);
                        return done;
                    });
                });
            if (when_idle) {
                go_on();
                Drains &d = g->drains;
                ++d.count, d.late += !idle;
                if (const uint64_t us = now_usec() - held; us > d.longest_us) d.longest_us = us;
            }
            return result;
        };
        f = change(false);
        if (f ==
            Fault::
                PmicTimeout) { /* somebody else had the bus for long: once more. It checks first that nothing has changed yet */
            klog("[MT6893-GPU] clock: %s, once more in a second\n", name(f));
            for (uint32_t ms = 0u; ms < 1000u && !halting(); ms += 10u)
                kpi_IOSleep(10u);
            if (!halting()) f = change(true);
        }
        if (f != Fault::None) {
            Fault back = power.fall_back(locked);
            for (uint32_t again = 0u; back != Fault::None && again < 5u; ++again) {
                kpi_IOSleep(1u);
                back = power.fall_back(locked);
            }
            klog("[MT6893-GPU] clock: %u to %u kHz FAILED: %s; 350 MHz from now on%s%s\n",
                 kSteps[clock_step()].khz, kSteps[step].khz, name(f),
                 back == Fault::None ? "" : ", NOT REACHED: ", back == Fault::None ? "" : name(back));
            if (back != Fault::None)
                give_up_gpu();
            else
                (void)locked([] {
                    g->gpu.clock_is(kSteps[0].khz);
                    return 0;
                });
        }
        __atomic_store_n(&g->step, f == Fault::None ? step : 0u, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&g->changing, 0u, __ATOMIC_SEQ_CST);
    return f;
}
bool lie_down() noexcept {
    return !halting() && g->env.locked([] { return g->gpu.lie_down(); });
}
void get_up() noexcept {
    (void)g->env.locked([] {
        g->gpu.get_up();
        return 0;
    });
}
Fault check_clock() noexcept {
    return g->io.simulated ? Fault::None : Power<SocBus>(g->soc).check_step(clock_step());
}
ClockReading read_clock() noexcept {
    if (g->io.simulated) return {};
    const State s = Power<SocBus>(g->soc).read_state();
    return {s.on_pll() ? pll_khz(s.pll_rate) : 26000u,
            s.pmic == Fault::None ? gpu_supply_uv(s.gpu_actual) : 0u,
            s.pmic == Fault::None ? sram_supply_uv(s.sram_code) : 0u};
}
Cycles read_cycles(bool start) noexcept {
    if (g->io.simulated) return {};
    constexpr uint32_t kCommand = 0x30u, kStartCounting = 5u, kCycles = 0x90u; /* and its upper half */
    return g->env.locked([=] {
        if (start) g->io.write(kCommand, kStartCounting);
        uint32_t high = g->io.read(kCycles + 4u), low = g->io.read(kCycles);
        if (const uint32_t again = g->io.read(kCycles + 4u);
            again != high) { /* the lower half has just wrapped */
            high = again;
            low = g->io.read(kCycles);
        }
        return Cycles{uint64_t{high} << 32 | low, now_usec()};
    });
}

bool clean_gpu_caches() noexcept {
    if (g->io.simulated) return true;
    constexpr uint32_t kRaw = 0x20u, kClear = 0x24u, kCommand = 0x30u, kCleanInvalidate = 8u,
                       kDone = 1u << 17;
    return g->env.locked([=] {
        g->io.write(kClear, kDone);
        g->io.write(kCommand, kCleanInvalidate);
        for (uint32_t us = 0u; us < 2000u; us += 5u) {
            if (g->io.read(kRaw) & kDone) return g->io.write(kClear, kDone), true;
            udelay(5u);
        }
        return false;
    });
}

/* The bootloader and the next system find the GPU as they know it. Only once nothing else changes the clock any more. */
void clock_to_start() noexcept {
    const uint32_t step = clock_step();
    Fault f = g->clock_fault; /* then it is at 350 MHz already */
    if (step != 0u && f == Fault::None && !g->io.simulated) {
        const auto locked = [](auto change) { return g->env.locked(change); };
        Power<SocBus> power(g->soc);
        f = power.to_step(step, 0u, locked);
        if (f != Fault::None) (void)power.fall_back(locked);
    }
    __atomic_store_n(&g->step, 0u, __ATOMIC_RELEASE);
    const ClockReading c = read_clock();
    klog("[MT6893-GPU] clock at the end: from %u kHz to PLL %u kHz, GPU supply %u uV, SRAM %u uV: %s\n",
         kSteps[step].khz, c.pll_khz, c.gpu_uv, c.sram_uv, f == Fault::None ? "ok" : name(f));
}

/* For the halt: the GPU writes to memory by itself. */
bool quiesce(uint32_t wait_ms) noexcept {
    __atomic_store_n(&g_halting, true, __ATOMIC_SEQ_CST);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (!__atomic_load_n(&g, __ATOMIC_ACQUIRE) || !g->env.kernel.simple) return true;
    for (uint32_t ms = 0u; ms < wait_ms && __atomic_load_n(&g->changing, __ATOMIC_SEQ_CST); ++ms)
        kpi_IOSleep(1); /* the change ends by itself; whatever step it leaves is a right one */
    (void)drain_accelerator(wait_ms);
    const bool quiet = g->env.locked([] { return g->gpu.halt(); });
    if (!__atomic_load_n(&g->changing, __ATOMIC_SEQ_CST)) clock_to_start();
    return quiet;
}

} // namespace malum::mt6893_gpu
