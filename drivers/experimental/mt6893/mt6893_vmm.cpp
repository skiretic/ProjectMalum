// SPDX-License-Identifier: MIT
/* kern.hv_vmm_present: 1 for nearly everybody, because this macOS is the one for virtual machines. A program that would
 * leave our hardware alone for that reason is told 0:
 * - corebrightnessd, if the backlight's driver runs. In a virtual machine it leaves the brightness to the host.
 * - bluetoothd, see bt_serial_port.cpp. */

#include "mt6893_backlight.hpp"
#include "vma2_kpi.hpp"

extern "C" int malum_hv_vmm_present_hook(void *oidp, void *arg1, int arg2, void *req);

namespace {
bool same(const char *a, const char *b) noexcept {
    while (*a && *a == *b)
        ++a, ++b;
    return *a == *b;
}
} // namespace

extern "C" int malum_mt6893_vmm_hook(void *oidp, [[maybe_unused]] void *arg1, [[maybe_unused]] int arg2,
                                     void *req) {
    char name[32] = {};
    kpi_proc_selfname(name, static_cast<int>(sizeof(name)));
    const bool brightness = same(name, "corebrightnessd");
#if defined(MALUM_BLUETOOTH) || defined(MALUM_BT_SIM)
    if (!brightness)
        return malum_hv_vmm_present_hook(oidp, arg1, arg2,
                                         req); // That one always hides it from corebrightnessd.
#endif
    uint32_t standard = 0u;
    (void)kpi_PE_get_default("vmm-present", &standard, sizeof(standard));
    int present = standard != 0u && !(brightness && malum::mt6893_backlight::running()) ? 1 : 0;
    return kpi_sysctl_handle_int(oidp, &present, 0, req);
}
