// SPDX-License-Identifier: MIT
#pragma once
/* What ufs_core.hpp and mt6893_ufs_power.hpp need from the kernel: registers, time, the log and the firmware call. */

#include "malum_platform.hpp"
#include "mt6893_ufs_power.hpp"
#include "mt6893_usb_proto.hpp"
#include "ufs_core.hpp"
#include "vma2_kpi.hpp"

#ifndef MALUM_HOST_TEST /* no C++ library in the kernel */
inline void *operator new(size_t, void *memory) noexcept {
    return memory;
}
#endif

namespace malum::mt6893_ufs {

struct KernelHost {
    MmioRegion regs, top, infra, phy;
    bool generic; /* a standard controller, as in QEMU: nothing around it needs a reset */
    bool restart; /* a cold start may be done */
    uint32_t max_gear;

    uint32_t rd(uint32_t off) const noexcept { return regs.rd32(off); }
    void wr(uint32_t off, uint32_t v) const noexcept { regs.wr32(off, v); }
    uint64_t now_us() const noexcept { return now_usec(); }
    void pause(uint32_t us) const noexcept { udelay(us); }
    void nap(uint32_t ms) const noexcept { kpi_IOSleep(ms); }
    void sync() const noexcept { platform::dsb_sy(); }
    bool is_ram(uint64_t phys, uint64_t bytes) const noexcept { return mt6893_usb::dma_in_ram(phys, bytes); }
    bool can_restart() const noexcept { return restart; }
    bool standard() const noexcept { return generic; }
    void note(const char *text, uint64_t a, uint64_t b) const noexcept {
        klog("[UFS] %s: %#llx %#llx\n", text, a, b);
    }

#if defined(MALUM_UFS_WRITES) || defined(MALUM_UFS_LINK_START) || defined(MALUM_UFS_USERDATA)
    const MmioRegion &block(Block b) const noexcept {
        return b == Block::Topckgen ? top : b == Block::Infracfg ? infra : b == Block::Phy ? phy : regs;
    }
    uint32_t rd(Block b, uint32_t off) const noexcept { return block(b).rd32(off); }
    void wr(Block b, uint32_t off, uint32_t v) const noexcept { block(b).wr32(off, v); }
    uint64_t firmware(uint64_t operation, uint64_t a, uint64_t b) const noexcept {
#ifdef MALUM_HOST_TEST
        return test_firmware(kFirmwareUfs, operation, a, b);
#else
        sync(); /* the firmware goes on from the registers as written so far */
        register uint64_t x0 __asm__("x0") = kFirmwareUfs;
        register uint64_t x1 __asm__("x1") = operation;
        register uint64_t x2 __asm__("x2") = a;
        register uint64_t x3 __asm__("x3") = b;
        register uint64_t x4 __asm__("x4") = 0u;
        register uint64_t x5 __asm__("x5") = 0u;
        register uint64_t x6 __asm__("x6") = 0u;
        register uint64_t x7 __asm__("x7") = 0u;
        __asm__ volatile("smc #0"
                         : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5), "+r"(x6), "+r"(x7)
                         :
                         : "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory",
                           "cc");
        return x0;
#endif
    }
    /* The vendor's part of the controller, the resets and the PHY, for mt6893_flashlink.hpp */
    using Area = mt6893_flashlink::Area;
    static constexpr Block block_of(Area area) noexcept {
        return area == Area::resets ? Block::Infracfg : area == Area::phy ? Block::Phy : Block::Ufs;
    }
    uint32_t rd_around(Area area, uint32_t off) const noexcept { return rd(block_of(area), off); }
    void wr_around(Area area, uint32_t off, uint32_t v) const noexcept { wr(block_of(area), off, v); }
    bool open_clocks() noexcept { return start_clocks(*this); }
    uint32_t gear() const noexcept { return generic ? 0u : max_gear; }
    void show(const char *when) noexcept {
        if (!generic) show_state(*this, when);
    }
#else
    /* No code that could change anything around the controller. ufs_guard.hpp refuses the cold start before these. */
    uint32_t rd_around(mt6893_flashlink::Area, uint32_t) const noexcept { return 0u; }
    void wr_around(mt6893_flashlink::Area, uint32_t, uint32_t) const noexcept {}
    uint64_t firmware(uint64_t, uint64_t, uint64_t) const noexcept { return ~0ULL; }
    bool open_clocks() const noexcept { return false; }
    uint32_t gear() const noexcept { return 0u; }
    void show(const char *) const noexcept {}
#endif

    /* Whether the link that Linux left can be used. Before the first access to the UFS block itself. */
    bool link_from_linux() noexcept {
        if (!top.map(kTopckgenPhys, 0x1000u) || !infra.map(kInfracfgPhys, 0x1000u) ||
            (restart && !phy.map(kPhyPhys, kPhyBytes))) {
            restart = false;
            return false;
        }
        const uint32_t mux = top.rd32(kTopUfsMux), gates = infra.rd32(kInfraGates);
        klog("[UFS] from Linux: clock %#x, gates %#x\n", mux, gates);
        if (const char *why = clocks_off(mux, gates)) {
            klog("[UFS] off: %s. Linux has to keep the link up (drivers/README.md)\n", why);
            return false;
        }
        wr(kRegDebugSelect, kDebugLink);
        const uint32_t hce = rd(ufs::kRegHce), hcs = rd(ufs::kRegHcs), clock = rd(kRegRefClock),
                       debug = rd(kRegDebug);
        klog("[UFS] from Linux: enable %#x, status %#x, reference clock %#x, link %#x, doorbell %#x, "
             "auto-hibernate %#x\n",
             hce, hcs, clock, debug, rd(ufs::kRegTrlDoorbell), rd(ufs::kRegAhit));
        if (const char *why = link_unusable(hce, hcs, clock, debug)) {
            klog("[UFS] off: %s\n", why);
            return false;
        }
        if (rd(ufs::kRegAhit) != 0u) wr(ufs::kRegAhit, 0u);
        return true;
    }
};

} // namespace malum::mt6893_ufs
