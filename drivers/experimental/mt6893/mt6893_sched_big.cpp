// SPDX-License-Identifier: MIT
/* Big cores first for what the user looks at: see mt6893_sched_big.hpp.
 *
 * With the kernel as it is, a thread stays where it is or goes to the idle core with the lowest number, and that is a small one: the
 * front program ran on small cores for 85 % of its time while a big one was idle. */

#include "mt6893_sched_big.hpp"

#include "malum_platform.hpp"
#include "mt6893_cpu_labels.hpp"
#include "vma2_kpi.hpp"

namespace malum::mt6893_sched_big {
namespace {

#ifdef MALUM_HOST_TEST
uint64_t g_data[11], *const g_kernel = g_data + 8; /* two counts, others' data; word, moves, mark */
uint64_t *at(uint64_t va) noexcept {
    return &g_data[(va - kMissedAt) / 8u];
}
#else
uint64_t *at(uint64_t va) noexcept {
    return reinterpret_cast<uint64_t *>(va);
} /* this kernel is never slid */
#endif

uint64_t g_warm = 0u, g_hot = 0u; /* the two words; 0: not in use */
uint32_t g_pauses = 0u;           /* atomic */
bool g_paused = false;            /* atomic */

void put(uint64_t w) noexcept {
    __atomic_store_n(at(kWordAt), w, __ATOMIC_RELEASE);
}

} // namespace

void start() noexcept {
    int mode = 0;
    if (!kpi_PE_parse_boot_argn("malum_sched_big", &mode, sizeof(mode)) || mode <= 0) {
        klog("[MT6893-CORES] all cores are equal to the scheduler\n");
        return;
    }
    if (*at(kMarkAt) != kMark) {
        klog("[MT6893-CORES] malum_sched_big: this kernel was built without it\n");
        return;
    }
    const int count = kpi_ml_get_cpu_count();
    const uint32_t cores = count < 1 ? 1u : static_cast<uint32_t>(count),
                   big = mt6893_cpu_labels::first_big();
    const uint32_t floor = mode == 1 || mode == 3 ? kFront : kNormal;
    uint64_t warm = word(cores, big, floor);
    if (warm != 0u && mode >= 3) warm |= kPull;
    if (warm == 0u) {
        klog("[MT6893-CORES] malum_sched_big: there is only one kind of core\n");
        return;
    }
    __atomic_store_n(&g_hot, word(cores, big, kNobody), __ATOMIC_RELEASE);
    put(warm);
    __atomic_store_n(&g_warm, warm,
                     __ATOMIC_RELEASE); /* last: from here on heat() changes the kernel's word */
    klog("[MT6893-CORES] big cores first from priority %u on, small ones first below %u, until %d C "
         "(malum_sched_big=%d)\n",
         floor, kNormal, kOffMc / 1000, mode);
}

void heat(int32_t chip_mc) noexcept {
    const uint64_t warm = __atomic_load_n(&g_warm, __ATOMIC_ACQUIRE);
    if (warm == 0u) return;
    const bool was = __atomic_load_n(&g_paused, __ATOMIC_ACQUIRE), now = hot(was, chip_mc);
    if (now == was) return;
    put(now ? __atomic_load_n(&g_hot, __ATOMIC_ACQUIRE) : warm);
    __atomic_store_n(&g_paused, now, __ATOMIC_RELEASE);
    if (now) (void)__atomic_fetch_add(&g_pauses, 1u, __ATOMIC_RELAXED);
}

bool counts(Counts &c, uint32_t &pauses, bool &paused) noexcept {
    if (__atomic_load_n(&g_warm, __ATOMIC_ACQUIRE) == 0u) return false;
    const auto count = [](uint64_t va) { return __atomic_load_n(at(va), __ATOMIC_RELAXED); };
    c = {count(kMovesAt), count(kMissedAt), count(kPullsAt)};
    pauses = __atomic_load_n(&g_pauses, __ATOMIC_RELAXED);
    paused = __atomic_load_n(&g_paused, __ATOMIC_ACQUIRE);
    return true;
}

} // namespace malum::mt6893_sched_big
