/* Bring-up of the MT6893's Mali-G77 MC9, in steps that a boot argument selects. Off without it.
 *
 *   malum_gpu=1  print the state that Linux left; reads only
 *   malum_gpu=2  supplies, clock and power islands, then the GPU's ID
 *   malum_gpu=3  reset, L2, cores and tiler on, MMU
 *   malum_gpu=4  jobs that write a value, and the time stamp, polled
 *   malum_gpu=5  the same with interrupts
 *   malum_gpu=6  a page fault and what must still work after it, then ten resets with a job after each
 *
 * Each step includes the ones before it, and the first failure ends the run: the cores are switched off and the
 * interrupts masked. The GPU keeps its power, as under Linux. Needs the node of pack.py --gpu. */

#include "g77_jm.hpp"
#include "irq_kernel.hpp"
#include "malum_platform.hpp"
#include "mt6893_gpu_checks.hpp"
#include "mt6893_gpu_power.hpp"
#include "mt6893_pmic.hpp"
#include "mt6893_usb_proto.hpp"

/* What <new> would declare. */
inline void *operator new(size_t, void *memory) noexcept {
    return memory;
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
        return mt6893_pmic::Session(1000u).update_from(static_cast<uint16_t>(expected), static_cast<uint16_t>(reg),
                                                       static_cast<uint16_t>(mask), static_cast<uint16_t>(bits));
    }
    void delay_us(uint32_t us) const noexcept {
        if (us >= 1000)
            kpi_IOSleep((us + 999) / 1000);
        else
            udelay(us);
    }
};

struct GpuIo final : g77::Io {
    MmioRegion region;
    uint32_t read(uint32_t reg) override { return region.rd32(reg); }
    void write(uint32_t reg, uint32_t value) override { region.wr32(reg, value); }
    void delay_us(uint32_t us) override { udelay(us); }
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
    g77::Gpu gpu{io, checks};
    Checks<Env> checks{env, gpu};
    IOService *nubs[kInterrupts] = {};
    uint32_t counts[kInterrupts] = {}, idle[kInterrupts] = {};
};
Device *g;

template <class Pred> bool Env::wait(uint32_t us, Pred pred) noexcept {
    const uint64_t start = now_usec();
    for (;;) {
        if (!interrupts)
            (void)locked([] {
                if (g->io.read(kStatus[1])) g->gpu.mmu_interrupt();
                g->gpu.job_interrupt();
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
    __atomic_fetch_add(&g->counts[i], 1, __ATOMIC_RELAXED);
    const bool cause = g->io.read(kStatus[i]) != 0;
    if (cause) {
        g->idle[i] = 0;
        if (i == 0) g->gpu.gpu_interrupt();
        if (i == 1) g->gpu.mmu_interrupt();
        if (i == 2) g->gpu.job_interrupt();
    }
    const bool stuck =
        !cause && ++g->idle[i] >= kMaxIdle; /* not from the GPU: it would keep the core busy for good */
    kpi_IOSimpleLockUnlock(g->env.kernel.simple);
    if (stuck) (void)kpi_IOService_disableInterrupt(nub, source);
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
    g->env.log("%s: clock input %u%s, PLL %s, %u kHz (%#x %#x %#x), bus protection %#x %#x %#x %#x %#x\n",
               when, s.mux >> 8 & 3, s.mux & kGpuMuxGate ? " (stopped)" : "", s.pll_runs() ? "on" : "off",
               pll_khz(s.pll_rate), s.pll_enable, s.pll_rate, s.pll_power, s.protection[0], s.protection[1],
               s.protection[2], s.protection[3], s.protection[4]);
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

/* The number of the last step that passed. */
uint32_t run(uint32_t last) noexcept {
    if (!g->soc.map() || !g->io.region.map(kGpuPhys, kGpuBytes) || !g->env.init()) {
        g->env.log("no memory\n");
        return 0;
    }
    Power<SocBus> power(g->soc);
    g->env.log("step 1: reading the state\n");
    const State before = power.read_state();
    print("before", before);
    if (before.pmic != Fault::None) return 0;
    if (last < 2) return 1;

    g->env.log("step 2: %s\n", before.all_on() ? "taking the running GPU over" : "power on");
    const Fault f = power.on(before);
    print("after", power.read_state());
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
    g->env.log("interrupts: GPU %u, MMU %u, jobs %u\n", count(0), count(1), count(2));
    return 6;
}

void bring_up(void *argument) noexcept {
    const auto last = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(argument));
    const uint32_t passed = run(last);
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

void start() noexcept {
    uint32_t last = 0;
    if (!kpi_PE_parse_boot_argn("malum_gpu", &last, sizeof(last)) || last == 0) return;
    if (last > 6) last = 6;
    IORegistryEntry *entry = kpi_IOBSDRegistryEntryForDeviceTree(kNode);
    if (!entry) return klog("[MT6893-GPU] off: no device tree node\n");
    kpi_OSObject_release(reinterpret_cast<const OSObject *>(entry));
    void *memory = kpi_IOMallocData(sizeof(Device));
    if (!memory) return klog("[MT6893-GPU] no memory\n");
    g = new (memory) Device;
    if (!kpi_IOCreateThread(bring_up, reinterpret_cast<void *>(uintptr_t{last})))
        klog("[MT6893-GPU] no thread\n");
}

} // namespace malum::mt6893_gpu
