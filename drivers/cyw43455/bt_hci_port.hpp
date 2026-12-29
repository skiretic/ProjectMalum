#pragma once
/* /dev/cu.BLTH for a chip driver that carries whole HCI packets, see bt_radio.hpp. */
#include "bt_radio.hpp"

namespace malum::bt {

/* Only during the single-threaded start of the kernel, once. `radio` stays for good. A worker thread publishes
 * the port and starts the radio; bluetoothd's open waits for that. A radio that does not
 * start twice in a row, now or after a crash, takes the port away with it. */
bool register_hci_port(HciRadio &radio, const char *class_name) noexcept;

} // namespace malum::bt
