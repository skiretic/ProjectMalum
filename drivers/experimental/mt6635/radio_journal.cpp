// SPDX-License-Identifier: MIT
#include "radio_journal.hpp"
#include "ufs_journal.hpp"

#include "vma2_kpi.hpp"

extern "C" {
/* mt6893_entry.cpp: straight to IOLog; and to snprintf, whose variadic arguments also go on the stack. */
void malum_iolog_direct(const char *format, const uint64_t *arguments, size_t count);
int malum_snprintf(char *out, size_t bytes, const char *format, const uint64_t *arguments, size_t count);
}

namespace malum::radio_journal {

namespace {

struct Journal {
    Lines lines;
    char copy[Lines::kBytes]; // The printing thread's own.
    IOSimpleLock *lock;       // Also taken with interrupts off.
    uint32_t every_seconds;
};
Journal *g_journal = nullptr;

void print(const char *format, uint64_t a = 0, uint64_t b = 0) noexcept {
    const uint64_t arguments[]{a, b};
    malum_iolog_direct(format, arguments, 2);
}

void note(const char *format, const uint64_t *arguments, size_t count) noexcept {
    auto *j = __atomic_load_n(&g_journal, __ATOMIC_ACQUIRE);
    char tag = 0;
    const uint32_t skip = j ? radio_line(format, tag) : 0;
    if (!skip) return;
    char line[200];
    const uint64_t now = now_usec() / 1000u;
    const uint64_t head[]{now / 1000u, now % 1000u, static_cast<uint64_t>(tag)};
    int used = malum_snprintf(line, sizeof(line), "%llu.%03llu %c ", head, 3);
    used += malum_snprintf(line + used, sizeof(line) - static_cast<size_t>(used), format + skip, arguments,
                           count);
    const uint32_t bytes =
        used < static_cast<int>(sizeof(line)) ? static_cast<uint32_t>(used) : sizeof(line) - 1;
    const bool interrupts = kpi_ml_set_interrupts_enabled(false);
    kpi_IOSimpleLockLock(j->lock);
    j->lines.add(line, bytes);
    kpi_IOSimpleLockUnlock(j->lock);
    kpi_ml_set_interrupts_enabled(interrupts);
}

void printer(void *arg) {
    auto *j = static_cast<Journal *>(arg);
    for (uint32_t copy = 1;; ++copy) {
        kpi_IOSleep(j->every_seconds * 1000u);
        const bool interrupts = kpi_ml_set_interrupts_enabled(false);
        kpi_IOSimpleLockLock(j->lock);
        const uint32_t used = j->lines.used(), lost = j->lines.lost();
        mem_copy(j->copy, j->lines.text(), used);
        kpi_IOSimpleLockUnlock(j->lock);
        kpi_ml_set_interrupts_enabled(interrupts);
        if (!used) continue;
        print("[RADIO-LOG] copy %llu, %llu older lines dropped\n", copy, lost);
        for (uint32_t at = 0; at < used;) {
            uint32_t end = at;
            while (j->copy[end] != '\n')
                ++end;
            j->copy[end] = 0;
            print("[R] %s\n", reinterpret_cast<uint64_t>(j->copy + at));
            at = end + 1;
        }
        print("[RADIO-LOG] end of copy %llu\n", copy);
    }
}

} // namespace

void start() noexcept {
    uint32_t seconds = 0;
    if (!kpi_PE_parse_boot_argn("malum_radio_log", &seconds, sizeof(seconds)) || !seconds) return;
    auto *j = static_cast<Journal *>(kpi_IOMallocData(sizeof(Journal)));
    if (!j) return;
    mem_zero(j, sizeof(*j));
    j->lock = kpi_IOSimpleLockAlloc();
    j->every_seconds = seconds < 5 ? 5 : seconds;
    if (!j->lock || !kpi_IOCreateThread(printer, j)) return;
    __atomic_store_n(&g_journal, j, __ATOMIC_RELEASE);
}

} // namespace malum::radio_journal

/* Every klog() of the kext ends here. */
extern "C" void malum_darwin_iolog_tramp(const char *format, const uint64_t *arguments, size_t count) {
    malum_iolog_direct(format, arguments, count);
    malum::radio_journal::note(format, arguments, count);
    malum::ufs_journal::note(format, arguments, count);
}
