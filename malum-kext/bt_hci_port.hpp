#pragma once
/* /dev/cu.BLTH for a chip driver that carries whole HCI packets, see bt_radio.hpp. */
#include "bt_radio.hpp"

namespace malum::bt {

/* Only during the single-threaded start of the kernel, once. `radio` stays for good. A worker thread starts it and then
 * publishes the port; if it does not start, bluetoothd finds no Bluetooth. */
bool register_hci_port(HciRadio &radio, const char *class_name) noexcept;

} // namespace malum::bt
