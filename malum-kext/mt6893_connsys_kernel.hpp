#pragma once
/* The kext's access to the MT6893's radio subsystem: the Bus of mt6893_connsys.hpp and mt6893_connsys_power.hpp.
 *
 * Both memory ranges lie outside macOS's RAM. They are mapped as device memory: no cache, no speculative reads, and only
 * aligned accesses. */

#include <stddef.h>
#include <stdint.h>

#include "malum_platform.hpp"
#include "mt6893_connsys_power.hpp"
#include "mt6893_pmic.hpp"
#include "vma2_kpi.hpp"

namespace malum::mt6893_connsys {

struct Window {
    uint32_t base, bytes;
};
/* Mapping touches nothing. The windows from 0x18000000 on are only accessed when Subsystem has found them on. */
constexpr Window kWindows[] = {
    {0x10001000u, 0x1000u},   {0x10005000u, 0x3000u},        {0x1020E000u, 0x1000u},
    {0x11EA0000u, 0x1000u},   {0x18000000u, 0x100000u},      {0x18400000u, 0x200000u},
    {0x18800000u, 0x100000u}, {kDmaMemory, kDmaMemoryBytes}, {kFirmwareMemory, kFirmwareMemoryBytes},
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

    /* The rails of the radios, and no others: rail_write_allowed(). */
    void set_rails(const RailVoltages &volts) noexcept { volts_ = volts; }
    bool pmic_read(uint16_t reg, uint16_t &value) noexcept {
        mt6893_pmic::Session pmic(500u);
        return pmic.read(reg, value);
    }
    bool pmic_update(uint16_t reg, uint16_t mask, uint16_t value) noexcept {
        mt6893_pmic::Session pmic(500u);
        return pmic.update(reg, mask, value, allowed, this);
    }
    bool pmic_write(uint16_t reg, uint16_t value) noexcept { return pmic_update(reg, 0xFFFFu, value); }

    template <class... A> void log(const char *format, A... a) noexcept { klog(format, a...); }

  private:
    static bool allowed(const void *self, uint16_t reg, uint16_t mask, uint16_t value) noexcept {
        return rail_write_allowed(static_cast<const KernelBus *>(self)->volts_, reg, mask, value);
    }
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
    RailVoltages volts_{};
};

} // namespace malum::mt6893_connsys
