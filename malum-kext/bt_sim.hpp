#pragma once
/* The simulated controller below macOS's Bluetooth port, for a kext built with --sim-bt. */
namespace malum::bt::sim {

/* Does nothing without the boot argument malum_bt_sim: 1 a working controller, 2 one that dies once after five
 * minutes, 3 one that never starts, 4 one that needs two minutes to start, 5 as 2, but it stays dead. */
void register_simulated_bluetooth() noexcept;

} // namespace malum::bt::sim
