// SPDX-License-Identifier: MIT
/* The MT6893's Wi-Fi as a RadioDevice for macOS's side of the driver (wifi_native_*). Only in a kext that was built with
 * build_mt6893_kext.py --wifi, and only with malum_wifi=1.
 *
 * The rings are polled: every millisecond while a link is up. The chip's two interrupt lines are not used yet. */

#include "mt6893_connsys_kernel.hpp"
#include "mt6893_wifi_radio.hpp"
#include "mt6893_wifi_station_device.hpp"
#include "wifi_native_registry.hpp"

inline void *operator new(size_t, void *memory) noexcept {
    return memory;
}

namespace malum::mt6893_wifi {
namespace {

using namespace wifi_native;
using mt6893_connsys::KernelBus;

constexpr RadioIdentity kIdentity{"MalumMT6893WiFiController", "MalumMT6893WiFiInterface", "MT6893WiFi",
                                  "MT6893WiFiFaults",          "Malum MT6893 driver",      "MT6635"};

bool g_tried = false;

class Radio final : public RadioDevice {
  public:
    Radio(KernelBus &bus, mt6893_connsys::Power<KernelBus> &power, IOLock *power_lock, IOLock *rest_lock,
          const WifiFiles &files) noexcept
        : power_lock_(power_lock), rest_lock_(rest_lock), files_(files), device_(bus, power) {}

    const RadioIdentity &identity() const noexcept override { return kIdentity; }
    RadioLink &link() noexcept override { return device_.link(); }

    bool start(const RadioEvents &events, uint8_t (&address)[6]) noexcept override {
        kpi_IOLockLock(power_lock_);
        const bool ok = device_.start(files_, events, address);
        kpi_IOLockUnlock(power_lock_);
        klog("[MT6893-WIFI] radio %s\n", ok ? "started" : "NOT started");
        return ok;
    }
    void stop() noexcept override {
        kpi_IOLockLock(power_lock_);
        const bool off = device_.stop();
        kpi_IOLockUnlock(power_lock_);
        if (!off) klog("[MT6893-WIFI] some of the radio STAYS ON\n");
    }
    void refuse(uint32_t starts) noexcept { device_.refuse(starts); }
    void dispose() noexcept override;
    bool can_try_again() const noexcept override { return true; }

    bool rest(Pace pace, bool moved) noexcept override {
        if (moved && (pace == Pace::Active || pace == Pace::Linked)) return true; /* there may be more */
        const uint64_t ms = pace == Pace::Active || pace == Pace::Linked ? 1u
                            : pace == Pace::Idle                         ? 10u
                                                                         : 50u;
        uint64_t now = 0u, delta = 0u;
        kpi_clock_get_uptime(&now);
        kpi_nanoseconds_to_absolutetime(ms * 1000000u, &delta);
        kpi_IOLockLock(rest_lock_);
        if (!woken_) (void)kpi_IOLockSleepDeadline(rest_lock_, &woken_, now + delta, 0u);
        woken_ = false;
        kpi_IOLockUnlock(rest_lock_);
        return true;
    }
    void wake() noexcept override {
        kpi_IOLockLock(rest_lock_);
        woken_ = true;
        kpi_IOLockWakeup(rest_lock_, &woken_, true);
        kpi_IOLockUnlock(rest_lock_);
    }

    bool quiesce() noexcept { return device_.quiesce(); }

  private:
    IOLock *const power_lock_, *const rest_lock_;
    const WifiFiles &files_;
    bool woken_ = false;
    StationDevice<KernelBus> device_;
};

Radio *g_radio = nullptr; /* never freed while quiesce() may use it */

void Radio::dispose() noexcept {
    __atomic_store_n(&g_radio, nullptr, __ATOMIC_RELEASE);
    stop();
    /* The memory stays: the halt path may be inside quiesce(). One radio per boot. */
}

} // namespace

bool register_wifi(KernelBus &bus, mt6893_connsys::Power<KernelBus> &power, IOLock *power_lock,
                   const WifiFiles &files) noexcept {
    IOLock *const rest_lock = kpi_IOLockAlloc();
    void *const memory = kpi_IOMallocData(sizeof(Radio));
    if (!rest_lock || !memory) return false;
    auto *const radio = new (memory) Radio(bus, power, power_lock, rest_lock, files);
    /* For a test of the further tries: so many starts fail, at most 3 of the 3. */
    uint32_t refuse = 0u;
    if (kpi_PE_parse_boot_argn("malum_wifi_refuse", &refuse, sizeof(refuse)) && refuse <= 3u)
        radio->refuse(refuse);
    __atomic_store_n(&g_radio, radio, __ATOMIC_RELEASE);
    const native::StationOptions options{false, true, false, false, true};
    const bool ok = native::start_native_station(*radio, options);
    /* Not before the last try: with Bluetooth on, a further try could not begin from no power. */
    __atomic_store_n(&g_tried, true, __ATOMIC_RELEASE);
    klog("[MT6893-WIFI] interface %s\n", ok ? "on its way" : "NOT registered");
    return ok;
}

bool quiesce_wifi() noexcept {
    Radio *const radio = __atomic_load_n(&g_radio, __ATOMIC_ACQUIRE);
    return !radio || radio->quiesce();
}

bool wifi_tried() noexcept {
    return __atomic_load_n(&g_tried, __ATOMIC_ACQUIRE);
}

} // namespace malum::mt6893_wifi
