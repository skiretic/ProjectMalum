// SPDX-License-Identifier: MIT
#include "bt_sim.hpp"

#include "bt_hci_port.hpp"
#include "bt_sim_controller.hpp"
#include "vma2_kpi.hpp"

namespace {
struct Place {
    void *memory;
};
} // namespace
inline void *operator new(size_t, Place place) noexcept {
    return place.memory;
}

namespace malum::bt::sim {

void register_simulated_bluetooth() noexcept {
    uint32_t mode = 0;
    if (!kpi_PE_parse_boot_argn("malum_bt_sim", &mode, sizeof(mode)) || !mode) return;
    void *memory = kpi_IOMallocData(sizeof(Controller));
    if (!memory) return;
    mem_zero(memory, sizeof(Controller));
    auto *radio = new (Place{memory}) Controller;
    radio->set_up([] { return now_usec(); }, [](uint8_t *to, uint32_t bytes) { kpi_read_random(to, bytes); },
                  [](uint16_t opcode, uint8_t status) {
                      klog("[MALUM-BT-SIM] command %04x -> status %u\n", opcode, status);
                  },
                  [](const char *what, uint32_t value) { klog("[MALUM-BT-SIM] %s: %u\n", what, value); },
                  {mode == 2 || mode == 5 ? 300000000ull : 0ull, mode == 3, mode == 5,
                   mode == 4 ? +[] { kpi_IOSleep(120000u); } : nullptr, mode == 6});
    klog("[MALUM-BT-SIM] simulated controller, port=%u\n",
         register_hci_port(*radio, "MalumSimulatedBluetoothUART"));
}

} // namespace malum::bt::sim
