// SPDX-License-Identifier: MIT
#pragma once

namespace malum::wifi_native::sim {

// Boot argument malum_wifi_sim: 1 publishes a Wi-Fi interface with the simulated radio, 2 also runs the test client.
// 3 and 4 are 2 with a radio whose first 2 or 7 starts fail: it comes up by itself, or when switched on for the second time.
void register_simulated_wifi() noexcept;

// `silent`: the radio does not run yet. Scans, joins and pings from a thread of its own, through the same handlers of Apple's as airportd.
bool start_test_client(bool silent) noexcept;

} // namespace malum::wifi_native::sim
