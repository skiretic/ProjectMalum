// SPDX-License-Identifier: MIT
#pragma once
/* The surface client of the accelerator service, for OpenGL's windows: mt6893_gl_surface.cpp. */
#include "vma2_kpi.hpp"

namespace malum::mt6893_gl {

constexpr uint32_t kClientType = 0x20u; /* kIOAccelSurface2ClientType */
/* Once, before the service is published. */
bool surface_client_ready() noexcept;
IOReturn open_surface_client(IOService *service, task_t task, void *security, uint32_t type,
                             OSDictionary *properties, IOUserClient **handler) noexcept;

} // namespace malum::mt6893_gl
