#pragma once

namespace malum::wifi_native::sim {

// Boot argument malum_wifi_sim: 1 publishes a Wi-Fi interface with the simulated radio, 2 also runs the test client.
void register_simulated_wifi() noexcept;

// Scans, joins and pings from a thread of its own, through the same handlers of Apple's as airportd.
bool start_test_client() noexcept;

} // namespace malum::wifi_native::sim
