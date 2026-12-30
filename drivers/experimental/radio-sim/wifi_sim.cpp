// SPDX-License-Identifier: MIT
#include "wifi_sim.hpp"

#include "vma2_kpi.hpp"
#include "wifi_native_registry.hpp"
#include "wifi_sim_radio.hpp"

namespace malum::wifi_native::sim {

void register_simulated_wifi() noexcept {
    uint32_t mode = 0;
    if (!kpi_PE_parse_boot_argn("malum_wifi_sim", &mode, sizeof(mode)) || !mode) return;
    auto *radio = make_radio(mode == 3 ? 2 : mode == 4 ? 7 : 0);
    const native::StationOptions options{false, false, false, true, true};
    const bool started = radio && native::start_native_station(*radio, options);
    klog("[MALUM-WIFI-SIM] simulated radio started=%u networks=%u\n", started, kNetworkCount);
    if (started && mode >= 2 && !start_test_client(mode == 4)) klog("[MALUM-WIFI-TEST] no thread\n");
}

} // namespace malum::wifi_native::sim
