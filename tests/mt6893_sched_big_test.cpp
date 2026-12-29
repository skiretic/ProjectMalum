// SPDX-License-Identifier: MIT
/* Host test: which cores the scheduler tries first, against a model of choose_processor(). */
#include <cstdio>
#include <cstring>
#include <initializer_list>

#define MALUM_HOST_TEST 1
#include "../boards/experimental/retroid-pocket-4-pro/boot/sched_big.h"
#include "mt6893_sched_big.cpp"

static int g_mode = 0, g_count = 8, g_bad = 0;
extern "C" {
int kpi_PE_parse_boot_argn(const char *name, void *out, int) {
    if (std::strcmp(name, "malum_sched_big") != 0 || g_mode == 0) return 0;
    std::memcpy(out, &g_mode, sizeof(int));
    return 1;
}
int kpi_ml_get_cpu_count() { return g_count; }
void malum_darwin_iolog_tramp(const char *, const uint64_t *, size_t) {}
}
uint32_t malum::mt6893_cpu_labels::first_big() noexcept { return 4u; }

#define CHECK(x) \
    do \
        if (!(x)) { \
            std::printf("line %d: %s\n", __LINE__, #x); \
            ++g_bad; \
        } \
    while (0)

namespace {
using namespace malum::mt6893_sched_big;

struct Kernel {
    alignas(8) char set[15616] = {}, cpu[8][256] = {}, thread[1024] = {};
    int last_chosen = 0;
    template <class T> static T &at(char *p, uint32_t offset) { return *reinterpret_cast<T *>(p + offset); }
    Kernel() {
        for (uint32_t i = 0u; i < 8u; ++i) {
            at<char *>(cpu[i], SB_CPU_PSET) = set;
            at<uint32_t>(cpu[i], SB_CPU_ID) = i;
        }
        at<uint64_t>(set, SB_PSET_RECOMMENDED) = 0xFFu;
    }
    void idle(uint64_t mask) { at<uint64_t>(set, SB_PSET_IDLE) = mask; }
    void recommended(uint64_t mask) { at<uint64_t>(set, SB_PSET_RECOMMENDED) = mask; }
    void priority(int base, int now) {
        at<int16_t>(thread, SB_THREAD_BASE_PRI) = static_cast<int16_t>(base);
        at<int16_t>(thread, SB_THREAD_SCHED_PRI) = static_cast<int16_t>(now);
    }
    /* choose_processor() as this kernel has it, up to the idle cores; -1: none is idle, it goes on to preempt or queue. */
    int choose(int hint, uint64_t w) {
        sb_prefer(set, thread, w);
        const uint64_t idle = at<uint64_t>(set, SB_PSET_IDLE) & at<uint64_t>(set, SB_PSET_RECOMMENDED);
        const uint64_t preferred = at<uint64_t>(set, SB_PSET_PREFERRED), left = at<uint64_t>(set, SB_PSET_LEFT);
        if (hint >= 0 && (idle >> hint & 1u) && (!(left >> hint & 1u) || !(idle & ~left))) return hint;
        const uint64_t after = last_chosen >= 63 ? 0u : ~0ull << (last_chosen + 1);
        for (const uint64_t want : {idle & preferred, left ? idle & ~left : 0u})
            if (want) return last_chosen = __builtin_ctzll(want & after ? want & after : want);
        return idle ? __builtin_ctzll(idle) : -1;
    }
    bool leaves(uint32_t core, uint64_t w) { return sb_should_leave(cpu[core], thread, w) != 0; }
};

void test_choice() {
    const uint64_t w = word(8u, 4u, kFront);
    CHECK(w == (0xF0u | 0x0Fu << 8 | 46ull << 16));
    /* Every set of idle cores, every hint: a core is found exactly if one is idle, and it is a big one for the front if there is any. */
    for (const int priority : {0, 4, 20, 30, 31, 37, 45, 46, 47, 63, 79, 80, 95, 97}) {
        for (uint64_t idle = 0u; idle < 256u; ++idle)
            for (int hint = -1; hint < 8; ++hint) {
                Kernel k, plain;
                k.idle(idle), plain.idle(idle);
                k.priority(priority, priority), plain.priority(priority, priority);
                const int got = k.choose(hint, w);
                CHECK((got >= 0) == (idle != 0u));
                if (got < 0) continue;
                CHECK(idle >> got & 1u);
                if (priority >= 46 && priority < 80) CHECK(got >= 4 || (idle & 0xF0u) == 0u);
                if (priority < 31) CHECK(got < 4 || (idle & 0x0Fu) == 0u);
                if (priority >= 80 || (priority >= 31 && priority < 46)) CHECK(got == plain.choose(hint, 0u));
                if (priority >= 46 && priority < 80 && hint >= 4 && (idle >> hint & 1u)) CHECK(got == hint); /* its caches */
            }
    }
    Kernel k;
    k.priority(47, 47);
    k.idle(0xFFu);
    k.recommended(0x0Fu); /* big cores that the kernel may not use */
    CHECK(k.choose(-1, w) >= 0 && k.choose(-1, w) < 4 && !k.leaves(0u, w));
    /* Off again after it was on: nothing stays behind. */
    k.recommended(0xFFu);
    CHECK(k.choose(-1, w) >= 4);
    CHECK(k.choose(-1, 0u) == 0 && k.at<uint64_t>(k.set, SB_PSET_PREFERRED) == 0u && k.at<uint64_t>(k.set, SB_PSET_LEFT) == 0u);
}

void test_leaving() {
    const uint64_t w = word(8u, 4u, kFront);
    Kernel k;
    k.priority(47, 40); /* sunk because it is busy */
    k.idle(0x20u);
    for (uint32_t i = 0u; i < 8u; ++i)
        CHECK(k.leaves(i, w) == (i < 4u));
    CHECK(!k.leaves(0u, 0u) && !k.leaves(0u, word(8u, 4u, kNobody)));
    /* It leaves only if choose_processor() then finds a big core, so it cannot come back at once. */
    for (uint64_t idle = 0u; idle < 256u; ++idle)
        for (const uint64_t allowed : {0xFFu, 0x0Fu, 0x3Fu}) {
            k.idle(idle), k.recommended(allowed);
            if (k.leaves(1u, w)) CHECK(k.choose(1, w) >= 4);
        }
    k.recommended(0xFFu);
    k.idle(0x20u);
    k.priority(20, 47); /* others wait for it */
    CHECK(k.leaves(0u, w));
    for (const int priority : {0, 31, 45, 80, 97}) {
        k.priority(priority, priority);
        CHECK(!k.leaves(0u, w));
    }
    k.priority(47, 97);
    CHECK(!k.leaves(0u, w));
    k.priority(47, 47);
    k.at<const void *>(k.thread, SB_THREAD_BOUND) = k.cpu[0];
    CHECK(!k.leaves(0u, w));
}

void test_driver() {
    Counts moves{};
    uint32_t pauses = 0u;
    bool paused = false;
    start();
    CHECK(g_kernel[0] == 0u && !counts(moves, pauses, paused));
    g_mode = 1;
    start(); /* a kernel without the code */
    CHECK(g_kernel[0] == 0u && !counts(moves, pauses, paused));
    g_kernel[2] = kMark;
    g_count = 4;
    start(); /* only small cores in use */
    heat(90000);
    CHECK(g_kernel[0] == 0u);
    g_count = 8;
    start();
    CHECK(g_kernel[0] == word(8u, 4u, 46u));
    heat(79999);
    CHECK(g_kernel[0] == word(8u, 4u, 46u));
    heat(80000);
    CHECK(g_kernel[0] == word(8u, 4u, kNobody));
    heat(75000);
    CHECK(g_kernel[0] == word(8u, 4u, kNobody));
    heat(74999);
    CHECK(g_kernel[0] == word(8u, 4u, 46u));
    CHECK(counts(moves, pauses, paused) && pauses == 1u && !paused);
    /* Hot: nobody prefers a big core, what can wait still prefers a small one. */
    Kernel k;
    k.idle(0xF1u);
    k.priority(47, 47);
    CHECK(k.choose(-1, word(8u, 4u, kNobody)) == 0);
    k.priority(4, 4);
    CHECK(k.choose(6, word(8u, 4u, kNobody)) == 0);
    g_mode = 2;
    start();
    CHECK(g_kernel[0] == word(8u, 4u, 31u));
    g_mode = 3;
    start();
    CHECK(g_kernel[0] == (word(8u, 4u, 46u) | kPull));
    heat(80000);
    CHECK(g_kernel[0] == word(8u, 4u, kNobody));
    heat(70000);
    CHECK(g_kernel[0] == (word(8u, 4u, 46u) | kPull));
    g_mode = 4;
    start();
    CHECK(g_kernel[0] == (word(8u, 4u, 31u) | kPull));
    CHECK(word(5u, 4u, 46u) == (0x10u | 0x0Fu << 8 | 46ull << 16) && word(1u, 4u, 46u) == 0u && word(8u, 9u, 46u) == 0u);
}

/* What a big core that becomes idle asks for, for every state of the small cores. */
void test_fetching() {
    const uint64_t w = word(8u, 4u, kFront) | kPull;
    CHECK(kPull == SB_PULL && (w & 0xFFFFFFFFu) == word(8u, 4u, kFront));
    Kernel k;
    void *cores[8];
    for (uint32_t i = 0u; i < 8u; ++i)
        cores[i] = k.cpu[i];
    const auto set = [&](uint32_t i, int state, int priority) {
        k.at<int32_t>(k.cpu[i], SB_CPU_STATE) = state;
        k.at<int32_t>(k.cpu[i], SB_CPU_PRI) = priority;
    };
    const auto from = [&](uint32_t cpu, uint64_t word) { return sb_pull_from(k.set, k.cpu[cpu], cores, word); };
    set(5u, SB_CPU_RUNNING, 63); /* a big core keeps its own */
    CHECK(from(4u, w) == -1);
    for (const int priority : {0, 31, 45, 46, 47, 79, 80, 97})
        for (int state = 0; state < 8; ++state) {
            set(2u, state, priority);
            const bool wanted = state == SB_CPU_RUNNING && priority >= 46 && priority < 80;
            CHECK(from(4u, w) == (wanted ? 2 : -1));
            CHECK(from(1u, w) == -1); /* a small core does not fetch */
            CHECK(from(4u, w & ~kPull) == -1 && from(4u, word(8u, 4u, kNobody) | kPull) == -1 && from(4u, 0u) == -1);
        }
    set(2u, SB_CPU_RUNNING, 47), set(3u, SB_CPU_RUNNING, 55), set(0u, SB_CPU_RUNNING, 85);
    CHECK(from(7u, w) == 3); /* the most important one that is not the kernel's */
    k.recommended(0x0Fu);
    CHECK(from(7u, w) == -1);
    k.recommended(0xFFu);
    cores[3] = nullptr;
    CHECK(from(7u, w) == 2);
    /* Whoever is asked gives its thread up, as the big core is idle then. */
    k.priority(47, 47), k.idle(1u << 7);
    CHECK(k.leaves(2u, w) && k.choose(2, w) == 7);
}

void test_misses() {
    const uint64_t w = word(8u, 4u, kFront);
    Kernel k;
    k.priority(47, 47);
    const auto missed = [&](uint32_t cpu) { return sb_missed(k.set, k.cpu[cpu], k.thread, w) != 0; };
    CHECK(!missed(0u));
    k.at<uint64_t>(k.set, SB_PSET_DISPATCHING) = 0x10u;
    CHECK(missed(0u) && !missed(4u) && !sb_missed(k.set, k.cpu[0], k.thread, 0u));
    k.at<uint64_t>(k.set, SB_PSET_DISPATCHING) = 0x02u;
    CHECK(!missed(0u));
    k.idle(0x80u);
    CHECK(missed(0u));
    k.priority(31, 31);
    CHECK(!missed(0u));
}
} // namespace

int main() {
    test_fetching();
    test_misses();
    test_choice();
    test_leaving();
    test_driver();
    return g_bad != 0;
}
