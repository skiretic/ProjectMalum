#pragma once
/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */

#include "wifi_native_wcl_scan.hpp"
#include "wifi_radio.hpp"

namespace malum::wifi_native::native {

// The receiver must copy the payload during the call, as the stock WCL path does.
using PostScanEvent = void (*)(void *, uint32_t, ByteView);

class ScanEvents {
  public:
    ScanEvents(PostScanEvent post, void *context, uint8_t (&storage)[kWclBeaconBytesMax]) noexcept
        : post_(post), context_(context), storage_(storage) {}

    void report(const ScanBss &bss) noexcept;
    void complete(uint32_t status) noexcept;

  private:
    PostScanEvent post_;
    void *context_;
    uint8_t (&storage_)[kWclBeaconBytesMax];
    bool completed_ = false;
};

// Runs on the radio worker, after a passive scan has been scheduled.
bool run_passive_wcl_scan(RadioLink &radio, ScanEvents &events) noexcept;

} // namespace malum::wifi_native::native
