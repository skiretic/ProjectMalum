// SPDX-License-Identifier: MIT
#pragma once
/* A RadioDevice without hardware: a few made-up networks in range, among them ones that fail in the ways real ones do.
 * It follows the rules of wifi_radio.hpp strictly, also where a real chip would forgive: frames encrypted with a wrong
 * or missing key are lost, group frames with an old counter are dropped, and a frame is encrypted with the key that is
 * in the radio when it leaves, not when it was handed over. */

#include "wifi_radio.hpp"
#include "wifi_sim_ap.hpp"

namespace malum::wifi_native::sim {

inline constexpr uint64_t kVanishAfterUs = 8000000, kGoneUs = 15000000, kBreakAfterUs = 5000000;

// The networks in range. All passwords are kPassword.
inline constexpr char kPassword[] = "malum-simulated";
inline constexpr uint8_t kOwnAddress[6]{2, 0x51, 0x4d, 0xff, 0, 1};
extern const Network kNetworks[];
extern const unsigned kNetworkCount;
const Network *find_network(ByteView name) noexcept;

// Null without memory. Freed by RadioDevice::dispose(). The first `failures` starts fail.
RadioDevice *make_radio(unsigned failures = 0) noexcept;

// What the access point saw go wrong, for tests.
struct Faults {
    unsigned undecryptable, bad_mics, dropped, rekeys;
};
Faults read_faults(RadioDevice &radio) noexcept;

} // namespace malum::wifi_native::sim
