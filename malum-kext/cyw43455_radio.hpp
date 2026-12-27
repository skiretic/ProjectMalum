#pragma once
/* The Raspberry Pi 5's CYW43455 as a RadioDevice: SDIO host, chip, firmware and ControlLink in one object. */

#include "cyw43455_firmware.hpp"
#include "wifi_radio.hpp"

namespace malum::wifi_native {

using IdentifyChip = bool (*)(sdio::Bcm2712Host &, Backplane &, WlanCores &, bool) noexcept;

// `fast`: the malum_wifi_fast bits, `diagnostics`: the malum_wifi_diag bits. The firmware has to stay mapped for the whole
// boot, since a restart loads it again. Null without memory.
RadioDevice *make_cyw43455_radio(bool is_d0, const MmioRegion &firmware, const FirmwareDescriptor &descriptor,
                                 IdentifyChip identify, uint32_t fast, uint32_t diagnostics) noexcept;

} // namespace malum::wifi_native
