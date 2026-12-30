// SPDX-License-Identifier: MIT
/* A clock identity for a machine without an Ethernet interface.
 *
 * Apple's IOTimeSyncClockManager builds the identity of the "TimeSync time" clock from the first three bytes of an Ethernet
 * interface's address and three random bytes, and registers itself only then. clocksyncd waits for it, and
 * WindowServer waits for clocksyncd at its start: without such an interface there is no desktop. Wi-Fi does not count, it
 * is no IOEthernetInterface and comes late.
 *
 * So if no interface has turned up some time after the start, this does the same with a made-up, locally administered
 * address. An interface that comes later changes nothing: the clock manager keeps the first identity that it has.
 * The places of the fields are checked when the kext is built (build_mt6893_kext.py FIELD_USES). */

#include "malum_platform.hpp"
#include "vma2_kpi.hpp"

extern "C" malum::IOService *kpi_IOTimeSyncClockManager_sharedClockManager(void);
extern "C" void kpi_IOTimeSyncClockManager_updateTranslationService(malum::IOService *self);

namespace malum::mt6893_clock_identity {
namespace {

constexpr uint32_t kWaitSeconds =
    15; /* for a real interface; with one, the identity is there within a few seconds */
constexpr uint32_t kIdentity = 160, kAudioDomain = 168, kDynamicBase = 176, kDynamicNext = 184, kValid = 187,
                   kLock = 248, kTranslation = 320;

template <class T> volatile T &field(IOService *manager, uint32_t offset) noexcept {
    return *reinterpret_cast<volatile T *>(reinterpret_cast<uintptr_t>(manager) + offset);
}

void thread(void *) {
    IOService *manager = nullptr;
    for (uint32_t second = 0;; ++second) {
        if (!manager) manager = kpi_IOTimeSyncClockManager_sharedClockManager();
        if (manager && field<uint8_t>(manager, kValid)) break;
        if (second < kWaitSeconds) {
            kpi_IOSleep(1000);
            continue;
        }
        /* The translation service is the last thing that its start() makes. */
        if (!manager || !field<uint64_t>(manager, kTranslation)) {
            klog("[MT6893-CLOCK] no clock manager: WindowServer may hang\n");
            break;
        }
        uint8_t random[3] = {};
        kpi_read_random(random, sizeof(random));
        const uint64_t identity = 0x026D6Cull << 40 | uint64_t{random[0]} << 32 | uint64_t{random[1]} << 24 |
                                  uint64_t{random[2]} << 16;
        IOLock *lock = reinterpret_cast<IOLock *>(field<uint64_t>(manager, kLock));
        kpi_IOLockLock(lock);
        const bool ours = !field<uint8_t>(manager, kValid);
        if (ours) {
            field<uint64_t>(manager, kIdentity) = identity;
            field<uint64_t>(manager, kDynamicBase) = identity | 1ull << 56;
            field<uint16_t>(manager, kDynamicNext) = 0;
            field<uint8_t>(manager, kValid) = 1;
        }
        kpi_IOLockUnlock(lock);
        if (!ours) break;
        kpi_IORegistryEntry_setPropU64(manager, "TimeSyncTimeClockID", identity, 64u);
        kpi_IORegistryEntry_setPropU64(manager, "TimeSyncTimeCoreAudioClockDomain",
                                       field<uint32_t>(manager, kAudioDomain), 32u);
        kpi_IOTimeSyncClockManager_updateTranslationService(manager);
        kpi_IOService_publishResource("IOTimeSyncClockManager", nullptr);
        kpi_IOService_registerService(manager, 0u);
        klog("[MT6893-CLOCK] no Ethernet interface: made-up clock identity %#llx\n", identity);
        break;
    }
    if (manager) kpi_OSObject_release(reinterpret_cast<const OSObject *>(manager));
}

} // namespace

void start() noexcept {
    if (!kpi_IOCreateThread(thread, nullptr)) klog("[MT6893-CLOCK] no thread: WindowServer may hang\n");
}

} // namespace malum::mt6893_clock_identity
