/* SPDX-License-Identifier: MIT */
/* Does a core without FEAT_LSE2 tear a load or a store of two registers? For Linux on the handheld, not part of the suite.
 *
 * objc_msgSend reads {function, selector} with one LDP while the runtime writes it with one STP, and trusts both to be
 * atomic. Here one core writes {n, n} with n going up, another reads. Two different halves are a torn access:
 *   "old first":  first half older than the second. For objc_msgSend that is the new selector with function 0, a crash.
 *   "old second": the other way round. For objc_msgSend that is a miss, harmless.
 * Pairs of cores: small (Cortex-A55) and big (Cortex-A78), from their MIDR. Two processes, one per core.
 *
 *   mt6893_pair_tear [milliseconds per line, default 2000]
 */
#define _GNU_SOURCE
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define SLOTS 4u /* 16 bytes each, all of one cache line */

struct shared {
    _Alignas(128) uint64_t slot[SLOTS][2];
    _Alignas(128) volatile uint32_t go, stop, unpinned;
    _Alignas(128) uint64_t reads, changes, old_first[SLOTS], old_second[SLOTS];
};

enum write_kind { WRITE_STP, WRITE_CASP };
enum read_kind {
    READ_LDP,
    READ_SECOND_FIRST, /* LDAR of the second half, then LDR of the first: torn only if the store is */
    READ_CASP,         /* atomic by the architecture: must be 0 with any writer that is atomic */
    READ_TWO,          /* two LDR, no promise at all: shows that the test finds torn reads */
};

static const struct {
    enum write_kind w;
    enum read_kind r;
    const char *name;
} kinds[] = {
    {WRITE_STP, READ_LDP, "stp / ldp"},
    {WRITE_CASP, READ_LDP, "casp / ldp"},
    {WRITE_STP, READ_SECOND_FIRST, "stp / ldar,ldr"},
    {WRITE_STP, READ_CASP, "stp / casp"},
    {WRITE_CASP, READ_TWO, "casp / ldr,ldr"},
};

static void casp(uint64_t *p, uint64_t old[2], uint64_t a, uint64_t b) {
    register uint64_t x0 __asm__("x0") = old[0];
    register uint64_t x1 __asm__("x1") = old[1];
    register uint64_t x2 __asm__("x2") = a;
    register uint64_t x3 __asm__("x3") = b;
    __asm__ volatile(".arch_extension lse\ncaspal x0, x1, x2, x3, [%4]"
                     : "+r"(x0), "+r"(x1)
                     : "r"(x2), "r"(x3), "r"(p)
                     : "memory");
    old[0] = x0;
    old[1] = x1;
}

static void pin(struct shared *s, int cpu) {
#ifdef __linux__
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    if (sched_setaffinity(0, sizeof(set), &set) != 0) s->unpinned = 1u;
#else
    (void)s;
    (void)cpu;
#endif
}

static void writer(struct shared *s, enum write_kind kind) {
    while (!s->go) {
    }
    for (uint64_t n = 1u; !s->stop; ++n) {
        for (uint32_t i = 0u; i < SLOTS; ++i) {
            uint64_t *p = s->slot[i];
            if (kind == WRITE_STP) {
                __asm__ volatile("stp %1, %1, [%0]" ::"r"(p), "r"(n) : "memory");
            } else {
                uint64_t old[2] = {n - 1u, n - 1u};
                casp(p, old, n, n);
            }
        }
        /* Uneven gaps, so that the reader gets the line at every point of a store. */
        for (uint32_t wait = (uint32_t)(n * 7u) & 63u; wait != 0u; --wait)
            __asm__ volatile("nop");
    }
}

static void reader(struct shared *s, enum read_kind kind) {
    uint64_t reads = 0u, changes = 0u, last[SLOTS] = {0u}, first[SLOTS] = {0u}, second[SLOTS] = {0u};
    while (!s->go) {
    }
    while (!s->stop) {
        for (uint32_t i = 0u; i < SLOTS; ++i) {
            uint64_t *p = s->slot[i], a, b;
            if (kind == READ_LDP) {
                __asm__ volatile("ldp %0, %1, [%2]" : "=&r"(a), "=&r"(b) : "r"(p) : "memory");
            } else if (kind == READ_SECOND_FIRST) {
                __asm__ volatile("ldar %1, [%3]\nldr %0, [%2]"
                                 : "=&r"(a), "=&r"(b)
                                 : "r"(p), "r"(p + 1)
                                 : "memory");
            } else if (kind == READ_CASP) {
                uint64_t v[2] = {0u, 0u};
                casp(p, v, 0u, 0u);
                a = v[0];
                b = v[1];
            } else {
                __asm__ volatile("ldr %0, [%2]\nldr %1, [%2, #8]" : "=&r"(a), "=&r"(b) : "r"(p) : "memory");
            }
            ++reads;
            changes += b != last[i];
            last[i] = b;
            /* The two loads of READ_SECOND_FIRST can be many stores apart: a newer first half is no fault there. */
            first[i] += a < b;
            second[i] += a > b && kind != READ_SECOND_FIRST;
        }
    }
    s->reads = reads;
    s->changes = changes;
    memcpy(s->old_first, first, sizeof(first));
    memcpy(s->old_second, second, sizeof(second));
}

static uint32_t part_of(int cpu) {
    char path[96];
    unsigned long long midr = 0u;
    snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/regs/identification/midr_el1", cpu);
    FILE *f = fopen(path, "r");
    if (f) {
        if (fscanf(f, "%llx", &midr) != 1) midr = 0u;
        fclose(f);
    }
    return (uint32_t)(midr >> 4) & 0xFFFu;
}

static int run(struct shared *s, int wcpu, int rcpu, const char *cores, uint32_t kind, uint32_t ms) {
    memset(s, 0, sizeof(*s));
    pid_t child[2];
    for (int i = 0; i < 2; ++i) {
        child[i] = fork();
        if (child[i] < 0) {
            perror("fork");
            s->stop = s->go = 1u;
            return 1;
        }
        if (child[i] == 0) {
            alarm(ms / 1000u + 5u); /* never left behind */
            pin(s, i == 0 ? wcpu : rcpu);
            if (i == 0)
                writer(s, kinds[kind].w);
            else
                reader(s, kinds[kind].r);
            _exit(0);
        }
    }
    usleep(20000);
    s->go = 1u;
    usleep(ms * 1000u);
    s->stop = 1u;
    int bad = 0;
    for (int i = 0; i < 2; ++i) {
        int status = 0;
        if (waitpid(child[i], &status, 0) < 0 || status != 0) bad = 1;
    }
    uint64_t first = 0u, second = 0u;
    for (uint32_t i = 0u; i < SLOTS; ++i) {
        first += s->old_first[i];
        second += s->old_second[i];
    }
    printf("%-10s %-15s reads %11llu changes %10llu old first %9llu old second %9llu  by offset", cores,
           kinds[kind].name, (unsigned long long)s->reads, (unsigned long long)s->changes,
           (unsigned long long)first, (unsigned long long)second);
    for (uint32_t i = 0u; i < SLOTS; ++i)
        printf(" %llu/%llu", (unsigned long long)s->old_first[i], (unsigned long long)s->old_second[i]);
    printf("%s%s\n", s->unpinned ? "  NOT PINNED" : "", bad ? "  FAILED" : "");
    fflush(stdout);
    return bad;
}

int main(int argc, char **argv) {
    const uint32_t ms = argc > 1 ? (uint32_t)atoi(argv[1]) : 2000u;
    if (ms == 0u || ms > 2800u) { /* 20 lines at most: below 60 s in all */
        fprintf(stderr, "1 to 2800 milliseconds\n");
        return 2;
    }
    struct shared *s = mmap(NULL, sizeof(*s), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0);
    if (s == MAP_FAILED) return 2;
    int small[2], big[2];
    uint32_t smalls = 0u, bigs = 0u;
    for (int cpu = 0; cpu < 8; ++cpu) {
        const uint32_t part = part_of(cpu);
        if (part == 0xD05u && smalls < 2u) small[smalls++] = cpu;
        if (part == 0xD41u && bigs < 2u) big[bigs++] = cpu;
    }
    int bad = 0;
    if (smalls < 2u || bigs < 2u) {
        printf("no Cortex-A55 and A78 found, any two cores:\n");
        for (uint32_t k = 0u; k < sizeof(kinds) / sizeof(kinds[0]); ++k)
            bad |= run(s, 0, 1, "any", k, ms);
        return bad;
    }
    printf("writer>reader, writes / reads. small = cpu %d %d, big = cpu %d %d\n", small[0], small[1], big[0],
           big[1]);
    for (uint32_t k = 0u; k < sizeof(kinds) / sizeof(kinds[0]); ++k) {
        bad |= run(s, small[0], small[1], "A55>A55", k, ms);
        bad |= run(s, big[0], small[1], "A78>A55", k, ms);
        bad |= run(s, small[0], big[1], "A55>A78", k, ms);
        bad |= run(s, big[0], big[1], "A78>A78", k, ms);
    }
    return bad;
}
