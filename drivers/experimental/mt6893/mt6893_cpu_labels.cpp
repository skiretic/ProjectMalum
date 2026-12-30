// SPDX-License-Identifier: MIT
/* The kind of each core, on the cpu nodes of the I/O Registry, where programs such as iStat Menus look for it. Without it they
 * show no cores at all.
 *
 * Not in the device tree that the kernel starts with: this kernel puts every core into one cluster, and with two kinds in it
 * the cluster has none, which makes hw.perflevel wrong. The kernel has read the tree long before this runs, so nothing here
 * changes how it schedules, and hw.nperflevels stays 1. Big cores first is mt6893_sched_big.cpp's. */

#include "mt6893_cpu_labels.hpp"

#include "malum_platform.hpp"
#include "vma2_kpi.hpp"

namespace malum::mt6893_cpu_labels {
namespace {

void set_data(IORegistryEntry *entry, const char *key, const void *bytes, uint32_t len) noexcept {
    if (OSData *d = kpi_OSData_withBytes(bytes, len)) {
        kpi_IORegistryEntry_setPropObj(entry, key, reinterpret_cast<OSObject *>(d));
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(d));
    }
}

/* "reg" of a cpu node. */
bool read_reg(IORegistryEntry *entry, uint32_t &reg) noexcept {
    OSObject *const o = kpi_IORegistryEntry_copyProperty(entry, "reg");
    if (!o) return false;
    const bool ok = kpi_OSData_getLength(o) >= sizeof(reg);
    if (ok) mem_copy(&reg, kpi_OSData_getBytesNoCopy(o), sizeof(reg));
    kpi_OSObject_release(o);
    return ok;
}

} // namespace

uint32_t first_big() noexcept {
    int n = 0;
    return kpi_PE_parse_boot_argn("malum_cpu_first_big", &n, sizeof(n)) && n > 0 ? static_cast<uint32_t>(n)
                                                                                 : 4u;
}

void publish() noexcept {
    int on = 1;
    if (kpi_PE_parse_boot_argn("malum_cpu_labels", &on, sizeof(on)) && on == 0) {
        klog("[MT6893-CORES] no labels: malum_cpu_labels=0\n");
        return;
    }
    const IORegistryPlane *const plane = kpi_IORegistryEntry_getPlane("IODeviceTree");
    IORegistryEntry *const cpus =
        plane ? kpi_IORegistryEntry_fromPath("/cpus", plane, nullptr, nullptr, nullptr) : nullptr;
    if (!cpus) {
        klog("[MT6893-CORES] no labels: no cpus node\n");
        return;
    }
    const uint32_t big = first_big();
    uint32_t small_cores = 0u, big_cores = 0u, numbered = 0u;
    char path[] = "/cpus/cpu0";
    for (uint32_t i = 0u; i < 8u; ++i) {
        path[sizeof(path) - 2u] = static_cast<char>('0' + i);
        IORegistryEntry *const cpu = kpi_IORegistryEntry_fromPath(path, plane, nullptr, nullptr, nullptr);
        if (!cpu) break;
        uint32_t reg = 0u;
        if (read_reg(cpu, reg)) {
            const Label l = label(core_number(reg), big);
            ++(l.type[0] == 'E' ? small_cores : big_cores);
            set_data(cpu, "cluster-type", l.type, sizeof(l.type));
            set_data(cpu, "l2-cache-size", &l.l2_bytes, sizeof(l.l2_bytes));
            /* The kernel numbers the nodes itself, in this order. */
            if (OSObject *const id = kpi_IORegistryEntry_copyProperty(cpu, "logical-cpu-id")) {
                kpi_OSObject_release(id);
            } else {
                kpi_IORegistryEntry_setPropU64(cpu, "logical-cpu-id", i, 32u);
                ++numbered;
            }
        }
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(cpu));
    }
    set_data(cpus, "e-core-count", &small_cores, sizeof(small_cores));
    set_data(cpus, "p-core-count", &big_cores, sizeof(big_cores));
    kpi_OSObject_release(reinterpret_cast<const OSObject *>(cpus));
    klog("[MT6893-CORES] labels: %u small, %u big; %u had no number\n", small_cores, big_cores, numbered);
}

} // namespace malum::mt6893_cpu_labels
