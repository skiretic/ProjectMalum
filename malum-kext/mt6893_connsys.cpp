/* The kext's side of mt6893_connsys.hpp: access to the registers and memory of the MT6893's radio subsystem, and the
 * first test of it.
 *
 * Boot argument malum_connsys: absent or 0 leaves the subsystem alone, 1 reads its state, 2 also takes it from the
 * firmware and stops its DMA, 3 also asks the running firmware what it can do, 4 also listens for networks. Needs the
 * device tree node of malum-boot/mt6893/pack.py. The test runs once, in a thread of its own, so a slow chip does not
 * hold up the start.
 *
 * Both memory ranges lie outside macOS's RAM. They are mapped as device memory: no cache, no speculative reads, and only
 * aligned accesses. */

#include <stddef.h>
#include <stdint.h>

#include "malum_platform.hpp"
#include "mt6893_wifi_takeover.hpp"
#include "vma2_kpi.hpp"

inline void *operator new(size_t, void *memory) noexcept {
    return memory;
}

namespace malum::mt6893_connsys {
namespace {

#define MT6893_CONNSYS_NODE "/arm-io/mt6893-connsys"

struct Window {
    uint32_t base, bytes;
};
/* Mapping touches nothing. The windows from 0x18000000 on are only accessed when Subsystem has found them on. */
constexpr Window kWindows[] = {
    {0x10001000u, 0x1000u},   {0x10006000u, 0x1000u},   {0x1020E000u, 0x1000u},
    {0x18000000u, 0x100000u}, {0x18400000u, 0x200000u}, {kDmaMemory, kDmaMemoryBytes},
};
constexpr unsigned kWindowCount = sizeof(kWindows) / sizeof(kWindows[0]);

class KernelBus {
  public:
    bool map() noexcept {
        for (unsigned i = 0u; i < kWindowCount; ++i) {
            va_[i] = kpi_ml_io_map(kWindows[i].base, kWindows[i].bytes);
            if (va_[i] == 0u) return false;
        }
        return true;
    }

    uint32_t rd(uint32_t at) noexcept {
        const volatile uint32_t *const p = find(at, 4u);
        if (!p) return kDeadRead;
        const uint32_t v = *p;
        platform::dsb_sy();
        return v;
    }
    void wr(uint32_t at, uint32_t value) noexcept {
        volatile uint32_t *const p = find(at, 4u);
        if (!p) return;
        platform::dsb_sy();
        *p = value;
        platform::dsb_sy();
    }
    void us(uint32_t n) noexcept { kpi_IODelay(n); }
    void ms(uint32_t n) noexcept { kpi_IOSleep(n); }
    uint64_t now_us() noexcept { return now_usec(); }
    void barrier() noexcept { platform::dsb_sy(); }

    void to_memory(uint32_t at, const void *from, uint32_t bytes) noexcept {
        volatile uint32_t *to = find(at, bytes);
        if (!to) return;
        const auto *p = static_cast<const uint8_t *>(from);
        for (; bytes != 0u; ++to) {
            const uint32_t n = bytes < 4u ? bytes : 4u;
            uint32_t v = 0u;
            for (uint32_t i = 0u; i < n; ++i)
                v |= static_cast<uint32_t>(p[i]) << i * 8u;
            *to = v;
            p += n;
            bytes -= n;
        }
    }
    void from_memory(void *to, uint32_t at, uint32_t bytes) noexcept {
        const volatile uint32_t *from = find(at, bytes);
        if (!from) return;
        auto *p = static_cast<uint8_t *>(to);
        for (; bytes != 0u; ++from) {
            const uint32_t n = bytes < 4u ? bytes : 4u, v = *from;
            for (uint32_t i = 0u; i < n; ++i)
                p[i] = static_cast<uint8_t>(v >> i * 8u);
            p += n;
            bytes -= n;
        }
    }
    /* Maintenance goes by physical address, so it also reaches lines that Linux loaded through a mapping of its own. */
    void discard_cache(uint32_t at, uint32_t bytes) noexcept {
        const auto start = reinterpret_cast<uintptr_t>(find(at, bytes));
        if (start == 0u) return;
        platform::dsb_sy();
        for (uintptr_t p = start; p < start + bytes; p += 64u)
            __asm__ volatile("dc civac, %0" ::"r"(p) : "memory");
        platform::dsb_sy();
    }
    template <class... A> void log(const char *format, A... a) noexcept {
        klog("[MT6893-CONNSYS] ");
        klog(format, a...);
    }

  private:
    volatile uint32_t *find(uint32_t at, uint32_t bytes) noexcept {
        for (unsigned i = 0u; i < kWindowCount; ++i) {
            const Window &w = kWindows[i];
            if (at >= w.base && at - w.base < w.bytes && bytes <= w.bytes - (at - w.base) && (at & 3u) == 0u)
                return reinterpret_cast<volatile uint32_t *>(va_[i] + (at - w.base));
        }
        klog("[MT6893-CONNSYS] BUG: access to %#x, %u bytes\n", at, bytes);
        return nullptr;
    }
    uintptr_t va_[kWindowCount] = {};
};

using Takeover = mt6893_wifi::Takeover<KernelBus>;

KernelBus g_bus;
struct Test {
    explicit Test(mt6893_wifi::Depth d) noexcept : takeover(g_bus), depth(d) {}
    Takeover takeover;
    mt6893_wifi::Depth depth;
};

void test_thread(void *argument) noexcept {
    auto *const test = static_cast<Test *>(argument);
    (void)test->takeover.run(test->depth);
    klog("[MT6893-CONNSYS] test over\n");
    kpi_IOFreeData(test, sizeof(*test));
    kpi_IOExitThread();
}

bool on_mt6893() noexcept {
    const IORegistryPlane *plane = kpi_IORegistryEntry_getPlane("IODeviceTree");
    IORegistryEntry *node =
        plane ? kpi_IORegistryEntry_fromPath(MT6893_CONNSYS_NODE, plane, nullptr, nullptr, nullptr) : nullptr;
    if (!node) return false;
    kpi_OSObject_release(reinterpret_cast<const OSObject *>(node));
    return true;
}

} // namespace

void start() noexcept {
    uint32_t depth = 0u;
    if (!kpi_PE_parse_boot_argn("malum_connsys", &depth, sizeof(depth)) || depth == 0u) return;
    if (!on_mt6893()) {
        klog("[MT6893-CONNSYS] off: no " MT6893_CONNSYS_NODE " in the device tree\n");
        return;
    }
    if (depth > static_cast<uint32_t>(mt6893_wifi::Depth::Scan)) {
        klog("[MT6893-CONNSYS] off: malum_connsys=%u is not known\n", depth);
        return;
    }
    if (!g_bus.map()) {
        klog("[MT6893-CONNSYS] could not map the registers\n");
        return;
    }
    klog("[MT6893-CONNSYS] test %u\n", depth);
    void *const memory = kpi_IOMallocData(sizeof(Test)); /* too large for a kernel stack */
    if (!memory) {
        klog("[MT6893-CONNSYS] out of memory\n");
        return;
    }
    if (!kpi_IOCreateThread(test_thread, new (memory) Test(static_cast<mt6893_wifi::Depth>(depth)))) {
        klog("[MT6893-CONNSYS] no thread\n");
        kpi_IOFreeData(memory, sizeof(Test));
    }
}

} // namespace malum::mt6893_connsys
