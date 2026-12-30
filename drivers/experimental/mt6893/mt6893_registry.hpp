// SPDX-License-Identifier: MIT
#pragma once
/* Our drivers start in the hook before the root device is looked for, while macOS still connects the nodes of the
 * device tree on other threads. IOService::registerService() does nothing but print "not registry member" if the
 * providers above a service do not lead to the root yet: then nobody ever finds that service (a start without a
 * display on the handheld, 2026-12-27). */
#include "vma2_kpi.hpp"

namespace malum::registry {

/* The topmost entry above 'service' in the service plane; itself when nothing is above it. Only to be compared. */
inline const void *top_of(const void *service) noexcept {
    const void *top = service;
    IORegistryEntry *held = nullptr;
    while (IORegistryEntry *parent = kpi_IORegistryEntry_copyParentEntry(top, kpi_gIOServicePlane)) {
        if (held) kpi_OSObject_release(reinterpret_cast<const OSObject *>(held));
        held = parent;
        top = parent;
    }
    if (held) kpi_OSObject_release(reinterpret_cast<const OSObject *>(held));
    return top;
}

inline bool connected(const void *service) noexcept {
    const void *resources = kpi_IOService_getResourceService();
    return service && resources && top_of(service) == top_of(resources) && top_of(resources) != resources;
}

inline bool wait_connected(const void *service, uint32_t ms) noexcept {
    for (uint32_t waited = 0u; !connected(service); waited += 5u) {
        if (waited >= ms) return false;
        kpi_IOSleep(5u);
    }
    return true;
}

/* Where a driver can attach: its own node, or IOResources if macOS does not connect that node. */
inline IOService *provider_for(IOService *node, const char *who) noexcept {
    if (connected(node)) return node;
    const bool late = wait_connected(node, 3000u);
    klog("[MT6893-KEXT] %s: its node was not in the registry yet, %s\n", who,
         late ? "waited for it" : "taking IOResources");
    return late ? node : kpi_IOService_getResourceService();
}

} // namespace malum::registry
