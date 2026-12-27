/* Access to the MT6359 power chip (mt6893_pmic.hpp) through the application processor's port of the wrapper's arbiter.
 * The bootloader sets the wrapper up and Linux leaves it running; nothing here changes its setup.
 *
 * Register facts from Linux: mtk-pmic-wrap.c (MT6873 layout) and clk-mt6893-infra_ao.c. */

#include <stdint.h>

#include "malum_platform.hpp"
#include "mt6893_pmic.hpp"
#include "mt6893_sd_power_proto.hpp"

namespace malum::mt6893_pmic {
namespace {

constexpr uint64_t kWrapPhys = 0x10026000ULL;
constexpr uint32_t kCommand = 0xC80u;
constexpr uint32_t kWriteData = 0xC84u;
constexpr uint32_t kReadData = 0xC94u;
constexpr uint32_t kValidClear = 0xCA4u;
constexpr uint32_t kState = 0xCA8u; /* bits 3:1: what the port does, bit 15: the wrapper is set up */
constexpr uint32_t kIdle = 0u;
constexpr uint32_t kValueWaits = 6u;
constexpr uint32_t kSetUp = 1u << 15;
constexpr uint32_t kWriteCommand = 1u << 29;
constexpr uint32_t kTimeoutUs = 10000u;
constexpr uint32_t kClockStatus = 0x90u;
constexpr uint32_t kClockBits = 3u; /* its timer and the port: Linux never stops them */

MmioRegion g_wrap, g_infra;
uint32_t g_taken;

bool wait_state(uint32_t wanted) noexcept {
    return platform::wait_us_until(kTimeoutUs, 5u,
                                   [=] { return ((g_wrap.rd32(kState) >> 1) & 7u) == wanted; });
}

/* A value that nobody fetched, from a read that timed out, blocks the port until it is cleared. */
bool wait_idle() noexcept {
    if (((g_wrap.rd32(kState) >> 1) & 7u) == kValueWaits) g_wrap.wr32(kValidClear, 1u);
    return wait_state(kIdle);
}

} // namespace

Session::Session(uint32_t wait_ms) noexcept {
    for (uint32_t waited = 0u; __atomic_exchange_n(&g_taken, 1u, __ATOMIC_ACQUIRE) != 0u; ++waited) {
        if (wait_ms != kForever && waited >= wait_ms) return;
        kpi_IOSleep(1u);
    }
    held_ = true;
    if ((!g_wrap.valid() && !g_wrap.map(kWrapPhys, mt6893_sd::kBlockBytes)) ||
        (!g_infra.valid() && !g_infra.map(mt6893_sd::kInfraAoPhys, mt6893_sd::kBlockBytes)))
        return;
    ready_ = (g_infra.rd32(kClockStatus) & kClockBits) == 0u && (g_wrap.rd32(kState) & kSetUp) != 0u;
}

Session::~Session() noexcept {
    if (held_) __atomic_store_n(&g_taken, 0u, __ATOMIC_RELEASE);
}

bool Session::read(uint16_t reg, uint16_t &value) noexcept {
    if (!ready_ || !wait_idle()) return false;
    g_wrap.wr32(kCommand, reg);
    if (!wait_state(kValueWaits)) return false;
    value = static_cast<uint16_t>(g_wrap.rd32(kReadData));
    g_wrap.wr32(kValidClear, 1u);
    return true;
}

bool Session::store(uint16_t reg, uint16_t mask, uint16_t value) noexcept {
    uint16_t now = 0u;
    if ((mask != 0xFFFFu && !read(reg, now)) || !ready_ || !wait_idle()) return false;
    g_wrap.wr32(kWriteData, (now & ~static_cast<uint32_t>(mask)) | (value & mask));
    g_wrap.wr32(kCommand, kWriteCommand | reg);
    return wait_idle();
}

bool Session::update(uint16_t reg, uint16_t mask, uint16_t value) noexcept {
    if (write_allowed(reg, mask)) return store(reg, mask, value);
    klog("[MT6893-PMIC] BUG: write to %#x, bits %#x, not sent\n", reg, mask);
    return false;
}

bool Session::update(uint16_t reg, uint16_t mask, uint16_t value, Allowed allowed,
                     const void *context) noexcept {
    if (allowed(context, reg, mask, value)) return store(reg, mask, value);
    klog("[MT6893-PMIC] BUG: write of %#x to %#x, bits %#x, not sent\n", value, reg, mask);
    return false;
}

} // namespace malum::mt6893_pmic
