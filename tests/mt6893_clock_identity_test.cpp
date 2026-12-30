// SPDX-License-Identifier: MIT
/* mt6893_clock_identity.cpp against a clock manager that is only its fields: when it makes an identity up, and when not. */
#include "../drivers/experimental/mt6893/mt6893_clock_identity.cpp"

#include <stdio.h>
#include <string.h>

namespace {
alignas(8) uint8_t g_manager[512];
bool g_locked;
unsigned g_seconds, g_appears, g_real_at, g_registered, g_updated, g_published, g_references, g_errors;
uint64_t g_property;
bool g_real_while_locking;

template <class T> T &at(unsigned offset) { return *reinterpret_cast<T *>(g_manager + offset); }
void check(bool ok, const char *what) {
    if (!ok) printf("FAIL: %s\n", what), ++g_errors;
}
void real_interface() { at<uint64_t>(160) = 0x5254001234560000ull, at<uint8_t>(187) = 1; }
void run(unsigned appears, unsigned real_at, bool started = true) {
    memset(g_manager, 0, sizeof(g_manager));
    g_seconds = g_registered = g_updated = g_published = g_references = 0, g_property = 0;
    g_appears = appears, g_real_at = real_at;
    at<uint64_t>(248) = 0x10C4, at<uint32_t>(168) = 0x74697379, at<uint16_t>(184) = 7;
    if (started) at<uint64_t>(320) = 1;
    malum::mt6893_clock_identity::start();
    check(!g_locked && !g_references, "lock and references are given back");
}
} // namespace

extern "C" {
malum::IOService *kpi_IOTimeSyncClockManager_sharedClockManager(void) {
    if (g_seconds < g_appears) return nullptr;
    ++g_references;
    return reinterpret_cast<malum::IOService *>(g_manager);
}
void kpi_IOTimeSyncClockManager_updateTranslationService(malum::IOService *) { check(!g_locked && at<uint8_t>(187), "update"), ++g_updated; }
void kpi_IOSleep(unsigned ms) { if (g_seconds += ms / 1000; g_seconds == g_real_at) real_interface(); }
void kpi_IOLockLock(malum::IOLock *lock) {
    check(reinterpret_cast<uintptr_t>(lock) == 0x10C4 && !g_locked, "lock"), g_locked = true;
    if (g_real_while_locking) real_interface();
}
void kpi_IOLockUnlock(malum::IOLock *) { check(g_locked, "unlock"), g_locked = false; }
void kpi_read_random(void *buffer, uint32_t bytes) { memcpy(buffer, "\xAB\xCD\xEF", bytes); }
bool kpi_IORegistryEntry_setPropU64(void *, const char *key, uint64_t value, unsigned bits) {
    if (bits == 64) g_property = value;
    else check(!strcmp(key, "TimeSyncTimeCoreAudioClockDomain") && value == 0x74697379, "audio domain");
    return true;
}
void kpi_IOService_publishResource(const char *key, malum::OSObject *) { g_published += !strcmp(key, "IOTimeSyncClockManager"); }
void kpi_IOService_registerService(malum::IOService *, malum::IOOptionBits) { check(g_updated == 1 && g_published == 1 && g_property, "registered last"), ++g_registered; }
void kpi_OSObject_release(const malum::OSObject *) { --g_references; }
void *kpi_IOCreateThread(malum::IOThreadFunc fn, void *arg) { return fn(arg), g_manager; }
void malum_darwin_iolog_tramp(const char *, const uint64_t *, size_t) {}
}

int main() {
    run(0, 0); /* no interface ever */
    check(g_registered == 1 && g_seconds == 15, "one identity after 15 seconds");
    check(at<uint64_t>(160) == 0x026D6CABCDEF0000ull && g_property == at<uint64_t>(160), "identity");
    check(at<uint64_t>(176) == 0x036D6CABCDEF0000ull && !at<uint16_t>(184) && at<uint8_t>(187) == 1, "dynamic identities");
    run(3, 9); /* an interface after 9 seconds */
    check(!g_registered && g_seconds == 9 && at<uint64_t>(160) == 0x5254001234560000ull, "a real one is kept");
    g_real_while_locking = true;
    run(0, 0); /* it comes in the last moment */
    g_real_while_locking = false;
    check(!g_registered && !g_property && at<uint64_t>(160) == 0x5254001234560000ull, "a real one is kept, last moment");
    run(99, 0); /* no clock manager */
    check(!g_registered && g_seconds == 15, "no clock manager");
    run(0, 0, false); /* it has not started */
    check(!g_registered && !at<uint8_t>(187), "not started");
    printf("mt6893 clock identity: %s\n", g_errors ? "FAILED" : "ok");
    return g_errors != 0;
}
