// SPDX-License-Identifier: MIT
/* Retroid Pocket 4 Pro (MediaTek MT6893) kext entry point, called in place of bsd_init's _IOFindBSDRoot. */

#include <stddef.h>
#include <stdint.h>

#include "bt_sim.hpp"
#include "mt6893_awake.hpp"
#include "mt6893_charge.hpp"
#include "mt6893_pd.hpp"
#include "mt6893_port_power.hpp"
#include "mt6893_clock.hpp"
#include "mt6893_clock_start.hpp"
#include "mt6893_cpu_labels.hpp"
#include "mt6893_sched_big.hpp"
#include "mt6893_guide.hpp"
#include "mt6893_heat.hpp"
#include "mt6893_load.hpp"
#include "mt6893_load_log.hpp"
#include "mt6893_power_key.hpp"
#include "mt6893_ram.hpp"
#include "mt6893_report.hpp"
#include "mt6893_safety.hpp"
#include "mt6893_screen_off.hpp"
#include "mt6893_touch.hpp"
#include "mt6893_traps.hpp"
#include "mt6893_unfreeze.hpp"
#include "nvram_controller.hpp"
#include "vma2_kpi.hpp"
#include "wifi_sim.hpp"

/* The compiler calls these for structure copies and clears. They and the way to IOLog() below are Malum's (cam396, MIT), today in
 * core/kext/kext_runtime.cpp there. */
extern "C" void *memcpy(void *dst, const void *src, size_t n) {
    auto *d = static_cast<volatile uint8_t *>(dst);
    const auto *s = static_cast<const volatile uint8_t *>(src);
    for (size_t i = 0; i < n; ++i)
        d[i] = s[i];
    return dst;
}

extern "C" void *memset(void *dst, int c, size_t n) {
    auto *d = static_cast<volatile uint8_t *>(dst);
    for (size_t i = 0; i < n; ++i)
        d[i] = static_cast<uint8_t>(c);
    return dst;
}

/* Darwin passes variadic arguments on the stack: x0 = format, x1 = arguments, x2 = count. radio_journal.cpp has klog()'s
 * malum_darwin_iolog_tramp() in front of it. */
__asm__(".text\n"
        ".balign 4\n"
        ".global malum_iolog_direct\n"
        "malum_iolog_direct:\n"
        "  stp x29, x30, [sp, #-16]!\n"
        "  mov x29, sp\n"
        "  cbz x2, 2f\n"
        "  lsl x3, x2, #3\n"
        "  add x3, x3, #15\n"
        "  and x3, x3, #~15\n"
        "  sub sp, sp, x3\n"
        "  mov x4, #0\n"
        "1:\n"
        "  ldr x5, [x1, x4, lsl #3]\n"
        "  str x5, [sp, x4, lsl #3]\n"
        "  add x4, x4, #1\n"
        "  cmp x4, x2\n"
        "  b.lo 1b\n"
        "2:\n"
        "  bl kpi_IOLog\n"
        "  mov sp, x29\n"
        "  ldp x29, x30, [sp], #16\n"
        "  ret\n");

/* The same for snprintf: x0 = text, x1 = its size, x2 = format, x3 = arguments, x4 = count. */
__asm__(".text\n"
        ".balign 4\n"
        ".global malum_snprintf\n"
        "malum_snprintf:\n"
        "  stp x29, x30, [sp, #-16]!\n"
        "  mov x29, sp\n"
        "  cbz x4, 2f\n"
        "  lsl x5, x4, #3\n"
        "  add x5, x5, #15\n"
        "  and x5, x5, #~15\n"
        "  sub sp, sp, x5\n"
        "  mov x6, #0\n"
        "1:\n"
        "  ldr x7, [x3, x6, lsl #3]\n"
        "  str x7, [sp, x6, lsl #3]\n"
        "  add x6, x6, #1\n"
        "  cmp x6, x4\n"
        "  b.lo 1b\n"
        "2:\n"
        "  bl kpi_snprintf\n"
        "  mov sp, x29\n"
        "  ldp x29, x30, [sp], #16\n"
        "  ret\n");

namespace malum::radio_journal {
void start() noexcept;
} // namespace malum::radio_journal
namespace malum::mt6893_msdc {
bool register_service() noexcept;
void root_device_resolved() noexcept;
} // namespace malum::mt6893_msdc
namespace malum::mt6893_ufs {
bool register_service() noexcept;
void root_device_resolved() noexcept;
} // namespace malum::mt6893_ufs

namespace malum::mt6893_iomfb {
bool register_service() noexcept;
}
namespace malum::mt6893_accel {
bool register_service() noexcept;
}
namespace malum::mt6893_clock_identity {
void start() noexcept;
} // namespace malum::mt6893_clock_identity
namespace malum::mt6893_connsys {
void start() noexcept;
} // namespace malum::mt6893_connsys

namespace malum::mt6893_audio {
bool register_service() noexcept;
} // namespace malum::mt6893_audio

namespace malum::mt6893_clock24 {
void start() noexcept;
} // namespace malum::mt6893_clock24

namespace malum::mt6893_pad {
void start() noexcept;
} // namespace malum::mt6893_pad
namespace malum::mt6893_backlight {
void start() noexcept;
} // namespace malum::mt6893_backlight
namespace malum::mt6893_gpu {
bool start(bool display) noexcept;
} // namespace malum::mt6893_gpu

extern "C" int malum_mt6893_before_find_bsd_root(char *rootName, unsigned int rootNameSize, uint32_t *rootDev,
                                                 uint32_t *flags) {
    static bool s_started = false;
    if (!s_started) {
        s_started = true;
        malum::klog("[MT6893-KEXT] online\n");
        malum::radio_journal::start();
        malum::mt6893_safety::start();
        malum::mt6893_clock_start::run(); /* before the GPU: both use the same way to a power chip */
        malum::mt6893_traps::start();
        malum::mt6893_ram::start(); /* its test wants the memory before the others take it */
        (void)malum::nvram::register_controller();
        (void)malum::mt6893_msdc::register_service();
        const bool display = malum::mt6893_iomfb::register_service();
        if (!malum::mt6893_gpu::start(display) && display) (void)malum::mt6893_accel::register_service();
        if (display) malum::mt6893_clock_identity::start(); /* WindowServer waits for it */
        malum::mt6893_clock24::start();
        (void)malum::mt6893_ufs::register_service();
        malum::mt6893_connsys::start();
        (void)malum::mt6893_audio::register_service();
        malum::mt6893_pad::start();
        malum::mt6893_touch::start();
        malum::mt6893_buttons::start();
        malum::mt6893_power_key::start();
        if (display) malum::mt6893_backlight::start();
        malum::mt6893_guide::start();
        malum::mt6893_clock::start();
        malum::mt6893_screen_off::start();
        malum::mt6893_cpu_labels::publish();
        malum::mt6893_sched_big::start();
        (void)malum::mt6893_awake::hold();
        malum::mt6893_pd::start(); /* before the two that ask it */
        malum::mt6893_charge::start();
        malum::mt6893_port_power::start();
        malum::mt6893_heat::start();
        malum::mt6893_load::start();
        malum::load_log::start();
        malum::mt6893_report::start();
        malum::mt6893_unfreeze::start();
#ifdef MALUM_WIFI_SIM
        malum::wifi_native::sim::register_simulated_wifi();
#endif
#ifdef MALUM_BT_SIM
        malum::bt::sim::register_simulated_bluetooth();
#endif
    }
    const int rc = kpi_IOFindBSDRoot(rootName, rootNameSize, rootDev, flags);
    malum::mt6893_msdc::root_device_resolved();
    malum::mt6893_ufs::root_device_resolved();
    return rc;
}
