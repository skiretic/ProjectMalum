/* Which functions of the kernel does macOS's Wi-Fi switch reach? tests/test_wifi_native.py cuts station_enable() and
 * station_disable() out of the driver. Everything around them is made up here. */
#include "vma2_kpi.hpp"

#include <cstdio>
#include <cstring>

using namespace malum;

namespace {
constexpr uint32_t kSlots = kpi::kVtableSlotsIO80211InfraProtocol;
uint32_t called = ~0u;
unsigned seen_flags;
void *seen_self;
IOReturn answer;

template <uint32_t slot> IOReturn method(void *self, unsigned flags) {
    called = slot;
    seen_self = self;
    seen_flags = flags;
    return answer;
}
IOReturn other(void *, unsigned) {
    called = kSlots;
    return answer;
}

struct Endpoint {
    void *lock;
    bool mac_pending;
    uint8_t pending_address[6], radio_address[6];
};
struct {
    Endpoint *endpoint;
} registry;
int queues = -1, addresses;
void toggle_all_queues(bool on) {
    queues = on;
}
void set_link_layer_address(void *, const uint8_t (&)[6]) {
    ++addresses;
}
} // namespace

extern "C" uint64_t table[kSlots + 2u];
uint64_t table[kSlots + 2u];
#define kpi_vtable_IO80211InfraProtocol table
#define kpi_IOLockLock(lock) (void)(lock)
#define kpi_IOLockUnlock(lock) (void)(lock)
#define mem_copy std::memcpy

namespace {
#include "wifi_station_code.inc"
} // namespace

int main() {
    for (uint64_t &word : table)
        word = reinterpret_cast<uint64_t>(&other);
    table[2u + kpi::kSlotWifiStaEnable] = reinterpret_cast<uint64_t>(&method<kpi::kSlotWifiStaEnable>);
    table[2u + kpi::kSlotWifiStaDisable] = reinterpret_cast<uint64_t>(&method<kpi::kSlotWifiStaDisable>);
    Endpoint endpoint{};
    registry.endpoint = &endpoint;
    int self = 0, bad = 0;
    const auto check = [&bad](bool ok, const char *name) {
        if (!ok) std::printf("FAIL %s: slot %u\n", name, called);
        bad += !ok;
    };
    answer = kIOReturnSuccess;
    check(station_enable(&self, 5u) == kIOReturnSuccess && called == kpi::kSlotWifiStaEnable &&
              seen_self == &self && seen_flags == 5u && queues == 1 && addresses == 1,
          "on");
    check(station_disable(&self, 6u) == kIOReturnSuccess && called == kpi::kSlotWifiStaDisable &&
              seen_flags == 6u && queues == 0,
          "off");
    answer = kIOReturnError; /* then nothing is switched on */
    check(station_enable(&self, 0u) == kIOReturnError && queues == 0 && addresses == 1, "on, refused");
    return bad != 0;
}
