// SPDX-License-Identifier: MIT
#pragma once
/* The MT6893's Wi-Fi interface for macOS: mt6893_wifi_radio.cpp. */

#include "mt6893_connsys_kernel.hpp"
#include "mt6893_wifi_start.hpp"

namespace malum::mt6893_wifi {

/* Starts the radio and registers the interface. Everything passed in stays for good. */
bool register_wifi(mt6893_connsys::KernelBus &bus, mt6893_connsys::Power<mt6893_connsys::KernelBus> &power,
                   IOLock *power_lock, const WifiFiles &files) noexcept;

/* The end of macOS: the radio's DMA stops. False if it does not. */
bool quiesce_wifi() noexcept;
/* The first start is over, well or not. */
bool wifi_tried() noexcept;

} // namespace malum::mt6893_wifi
