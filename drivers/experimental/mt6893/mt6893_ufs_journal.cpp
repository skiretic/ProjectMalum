// SPDX-License-Identifier: MIT
#include "radio_journal.hpp"
#include "ufs_journal.hpp"
#include "vma2_kpi.hpp"

extern "C" {
void malum_iolog_direct(const char *format, const uint64_t *arguments, size_t count);
int malum_snprintf(char *out, size_t bytes, const char *format, const uint64_t *arguments, size_t count);
}

namespace malum::ufs_journal {
namespace {

using Lines = radio_journal::Lines;
struct Journal {
    Lines lines;
    char copy[Lines::kBytes]; /* the printing thread's own */
    IOSimpleLock *lock;
    uint32_t number;
};
Journal *g_journal = nullptr;

class Hold {
  public:
    explicit Hold(IOSimpleLock *lock) noexcept
        : lock_(lock), interrupts_(kpi_ml_set_interrupts_enabled(false)) {
        kpi_IOSimpleLockLock(lock_);
    }
    ~Hold() noexcept {
        kpi_IOSimpleLockUnlock(lock_);
        kpi_ml_set_interrupts_enabled(interrupts_);
    }
    Hold(const Hold &) = delete;
    Hold &operator=(const Hold &) = delete;

  private:
    IOSimpleLock *lock_;
    bool interrupts_;
};

void print(const char *line) noexcept {
    const uint64_t argument = reinterpret_cast<uint64_t>(line);
    malum_iolog_direct("[U] %s\n", &argument, 1u);
}

void printer(void *arg) noexcept {
    auto *j = static_cast<Journal *>(arg);
    constexpr uint32_t kPauses[] = {10u, 10u, 25u}; /* a run of 90 s has all of the copies */
    for (const uint32_t seconds : kPauses) {
        kpi_IOSleep(seconds * 1000u);
        uint32_t used = 0u;
        {
            Hold hold(j->lock);
            used = j->lines.used();
            mem_copy(j->copy, j->lines.text(), used);
        }
        for (uint32_t at = 0u; at < used;) {
            uint32_t end = at;
            while (j->copy[end] != '\n')
                ++end;
            j->copy[end] = '\0';
            print(j->copy + at);
            at = end + 1u;
        }
    }
    for (;;)
        kpi_IOSleep(3600000u);
}

} // namespace

void start() noexcept {
    int on = 0;
    if (g_journal || !kpi_PE_parse_boot_argn("malum_ufs_log", &on, sizeof(on)) || on == 0) return;
    auto *j = static_cast<Journal *>(kpi_IOMallocData(sizeof(Journal)));
    if (!j) return;
    mem_zero(j, sizeof(*j));
    j->lock = kpi_IOSimpleLockAlloc();
    if (!j->lock || !kpi_IOCreateThread(printer, j)) return;
    __atomic_store_n(&g_journal, j, __ATOMIC_RELEASE);
}

void note(const char *format, const uint64_t *arguments, size_t count) noexcept {
    Journal *j = __atomic_load_n(&g_journal, __ATOMIC_ACQUIRE);
    const uint32_t skip = j ? prefix(format) : 0u;
    if (skip == 0u) return;
    char text[kText], sealed[kSealed];
    malum_snprintf(text, sizeof(text), format + skip, arguments, count);
    const uint32_t bytes = seal(sealed, __atomic_fetch_add(&j->number, 1u, __ATOMIC_RELAXED), text);
    print(sealed);
    Hold hold(j->lock);
    j->lines.add(sealed, bytes);
}

} // namespace malum::ufs_journal
