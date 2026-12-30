// SPDX-License-Identifier: MIT
/* Access to the MT6359 power chip (mt6893_pmic.hpp) through the application processor's port of the wrapper's arbiter.
 * The bootloader sets the wrapper up and Linux leaves it running; nothing here changes its setup.
 *
 * Hardware facts from Linux (GPL-2.0): drivers/soc/mediatek/mtk-pmic-wrap.c (MT6873 layout),
 * drivers/clk/mediatek/clk-mt6893-infra_ao.c. No code taken. */

#include <stdint.h>

#include "malum_platform.hpp"
#include "mt6893_i2c.hpp"
#include "mt6893_pmic.hpp"
#include "mt6893_sd_power_proto.hpp"

namespace malum::mt6893_pmic {
namespace {

bool g_loud_headphones = false, g_loud_speakers = false; /* atomic */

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

bool allow_loud_headphones() noexcept {
    const bool locked = mt6893_i2c::amplifiers_forbidden();
    __atomic_store_n(&g_loud_headphones, locked, __ATOMIC_RELEASE);
    return locked;
}

void allow_loud_speakers() noexcept {
    __atomic_store_n(&g_loud_speakers, true, __ATOMIC_RELEASE);
}

bool end_loud_headphones() noexcept {
    __atomic_store_n(&g_loud_headphones, false,
                     __ATOMIC_RELEASE); /* first: from here on the gain cannot go up again */
    uint16_t now = 0u;
    if (!Session(200u).read(0x260Cu, now) || (now & 31u) < 18u || (now >> 7 & 31u) < 18u) return false;
    mt6893_i2c::hold_amplifiers(false);
    return true;
}

bool Session::read(uint16_t reg, uint16_t &value) noexcept {
    if (!ready_ || !wait_idle()) return false;
    g_wrap.wr32(kCommand, reg);
    if (!wait_state(kValueWaits)) return false;
    value = static_cast<uint16_t>(g_wrap.rd32(kReadData));
    g_wrap.wr32(kValidClear, 1u);
    return true;
}

bool Session::update(uint16_t reg, uint16_t mask, uint16_t value) noexcept {
    return change(nullptr, reg, mask, value);
}
bool Session::update_from(uint16_t expected, uint16_t reg, uint16_t mask, uint16_t value) noexcept {
    return change(&expected, reg, mask, value);
}
bool Session::change(const uint16_t *expected, uint16_t reg, uint16_t mask, uint16_t value) noexcept {
    if (!write_allowed(reg, mask, value) &&
        !(__atomic_load_n(&g_loud_headphones, __ATOMIC_ACQUIRE) && loud_headphones_write(reg, mask, value)) &&
        !(__atomic_load_n(&g_loud_speakers, __ATOMIC_ACQUIRE) && loud_speakers_write(reg, mask, value))) {
        klog("[MT6893-PMIC] BUG: write to %#x, bits %#x = %#x, not sent\n", reg, mask, value);
        return false;
    }
    uint16_t now = 0u;
    if (!read(reg, now) || (expected && now != *expected) || !wait_idle()) return false;
    g_wrap.wr32(kWriteData, (now & ~static_cast<uint32_t>(mask)) | (value & mask));
    g_wrap.wr32(kCommand, kWriteCommand | reg);
    return wait_idle();
}

} // namespace malum::mt6893_pmic
