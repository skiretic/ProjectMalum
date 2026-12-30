/* SPDX-License-Identifier: MIT
 *
 * FJCVTZS on a busy macOS: does the kernel's emulation (core/kernel/flagm_fast.S) stay right, and leave everything else alone, while
 * timers, signals, sleeps and other threads interrupt it? tests/fjcvtzs_fast_test.c compares single values, this one the whole state.
 *
 *   clang -O2 -Wall -arch arm64 -mcpu=cortex-a76 -mmacosx-version-min=14 fjcvtzs_load.c fjcvtzs_load.S -o fjcvtzs_load
 *   fjcvtzs_load [SECONDS [THREADS [MISTAKE]]]     60 s, 16 threads
 *
 * Every thread loops: random values in x0 to x30, q0 to q31, NZCV and FPSR, its own FPCR, one FJCVTZS Wd, Dn with every pair of registers
 * in turn, 31 too, or eight times the same one. Then all of it must be as the architecture says: Wd with zeros above it, NZCV = 0Z00,
 * FPSR with IOC, IXC or IDC added, the rest as before. The expected result is calculated here, in another way than in the kernel.
 * Half of the threads get signals, whose handler runs FJCVTZS too; every fourth one sleeps now and then.
 *
 * x18 belongs to the system on macOS: it may be 0 after any interrupt. That is counted, not wrong; any other value is. The count also
 * shows how many interrupts came between loading the registers and storing them.
 *
 * At the first mistake it prints all registers and ends with 1. MISTAKE plants one on purpose, see kMistakes: it must be found.
 * An M1 differs from the architecture in one case: with FZ, a positive subnormal number sets Z. The program expects that only if the
 * processor has the instruction and does so when asked at the start, never of an emulation.
 *
 * On a processor that has the instruction this only tests the program itself: the last line says how long one takes. */
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define ULL(v) ((unsigned long long)(v))

struct state {
    uint64_t nzcv, fpsr, fpcr;
};
struct frame {
    uint64_t in_x[32], out_x[32]; /* [31] is not used */
    uint64_t in_q[32][2], out_q[32][2];
    struct state in, out;
    uint64_t saved[24];
};
_Static_assert(offsetof(struct frame, out_x) == 256 && offsetof(struct frame, in_q) == 512 &&
                   offsetof(struct frame, out_q) == 1024 && offsetof(struct frame, in) == 1536 &&
                   offsetof(struct frame, out) == 1560 && offsetof(struct frame, saved) == 1584,
               "fjcvtzs_load.S");
void fj_run(struct frame *f, const void *stub);
extern const uint32_t fj_one[1024][4], fj_eight[1024][12];

enum { kIOC = 1, kIXC = 0x10, kIDC = 0x80, kFlags = 0x0800009f }; /* QC and the six exception flags */
static const char *const kMistakes[] = {"none", "wd",   "high", "z",  "nzcv", "fpsr-lost", "fpsr-new",
                                        "ixc",  "fpcr", "x",    "x0", "q",    "q-high"};
enum { kNone, kWd, kHigh, kZ, kNzcv, kFpsrLost, kFpsrNew, kIxc, kFpcr, kX, kX0, kQ, kQHigh, kMistakeCount };

enum { kMaxThreads = 64 };
struct thread {
    pthread_t id;
    uint64_t rng, fpcr, rounds, usual, moves, cleared; /* cleared: x18 was 0 */
    _Atomic uint64_t signals;
    unsigned number;
};
static struct thread threads[kMaxThreads];
static atomic_int stop, failed;
static unsigned mistake;
static uint64_t signal_bits[4];
static int like_m1; /* see above */

static uint64_t rnd(uint64_t *s) {
    *s ^= *s << 13, *s ^= *s >> 7, *s ^= *s << 17;
    return *s;
}
static double number_of(uint64_t bits) {
    double d;
    memcpy(&d, &bits, 8);
    return d;
}
static uint64_t bits_of(double d) {
    uint64_t bits;
    memcpy(&bits, &d, 8);
    return bits;
}

/* The result from the definition: cut off the fraction, modulo 2^32; Z if nothing was lost, which -0.0 is not. FPCR is 0 here. */
static uint32_t expected(uint64_t bits, int fz, uint64_t *z, uint64_t *flags) {
    const double d = number_of(bits);
    *z = 0, *flags = 0;
    if (!isfinite(d)) {
        *flags = kIOC;
        return 0;
    }
    if (fz && fpclassify(d) == FP_SUBNORMAL) {
        *flags =
            kIDC; /* the value is 0, and yet Z stays clear: FPToFixedJS() asks for the fraction as it was */
        *z = like_m1 && !signbit(d);
        return 0;
    }
    const double whole = trunc(d);
    if (whole < -2147483648.0 || whole > 2147483647.0)
        *flags = kIOC;
    else if (whole != d)
        *flags = kIXC;
    else
        *z = !(d == 0 && signbit(d));
    return (uint32_t)(int64_t)fmod(whole, 4294967296.0);
}

static uint64_t value(uint64_t *s) {
    static const double kEdges[] = {0,
                                    0.5,
                                    1,
                                    1.5,
                                    2,
                                    2147483646,
                                    2147483647,
                                    2147483647.5,
                                    2147483648,
                                    2147483649,
                                    4294967295.,
                                    4294967296.,
                                    4294967297.5,
                                    4503599627370496.,
                                    9007199254740992.,
                                    0x1p83,
                                    0x1p84,
                                    0x1p1023};
    static const uint64_t kOthers[] = {1,
                                       0x000fffffffffffff,
                                       0x0010000000000000,
                                       0x7ff0000000000000,
                                       0x7ff8000000000000,
                                       0x7ff0000000000001,
                                       0x7fffffffffffffff};
    const uint64_t r = rnd(s), pick = r >> 32, sign = (r & 1) << 63;
    switch (r >> 1 & 7) {
    case 0: /* at an edge, or right beside it */
        return (bits_of(kEdges[pick % (sizeof(kEdges) / 8)]) + (r >> 4 & 3) % 3 -
                (kEdges[pick % (sizeof(kEdges) / 8)] != 0)) ^
               sign;
    case 1:
        return kOthers[pick % (sizeof(kOthers) / 8)] ^ sign;
    case 2:
        return rnd(s);
    case 3: /* 2^-2 to 2^86 */
        return (rnd(s) & 0x000fffffffffffff) | (1021 + pick % 89) << 52 | sign;
    case 4: /* 0 to 2^31 with a fraction */
        return bits_of((double)(pick & 0x7fffffff) + (double)(r >> 4 & 0xffff) / 65536) ^ sign;
    case 5:
        return bits_of((double)(pick & 1023)) ^ sign;
    default:
        return bits_of((double)(int32_t)pick);
    }
}

static pthread_mutex_t print_lock = PTHREAD_MUTEX_INITIALIZER;
static void show(const char *name, unsigned i, uint64_t in, uint64_t want, uint64_t got) {
    printf("%s %s%-2u in %016llx want %016llx got %016llx\n", want == got ? "  " : "->", name, i, ULL(in),
           ULL(want), ULL(got));
}
static void give_up(const struct thread *t, const struct frame *f, const uint64_t want_x[32],
                    const struct state *want, unsigned insn, int eight) {
    pthread_mutex_lock(&print_lock); /* never given back: the first one ends the program */
    atomic_store(&failed, 1);
    printf("WRONG: thread %u, round %llu, FJCVTZS W%u, D%u%s, value %016llx (%.17g), planted: %s\n",
           t->number, ULL(t->rounds), insn & 31, insn >> 5, eight ? ", eight times" : "",
           ULL(f->in_q[insn >> 5][0]), number_of(f->in_q[insn >> 5][0]), kMistakes[mistake]);
    for (unsigned i = 0; i < 31; ++i)
        show("x", i, f->in_x[i], want_x[i], f->out_x[i]);
    show("nzcv", 0, f->in.nzcv, want->nzcv, f->out.nzcv);
    show("fpsr", 0, f->in.fpsr, want->fpsr, f->out.fpsr);
    show("fpcr", 0, f->in.fpcr, want->fpcr, f->out.fpcr);
    for (unsigned i = 0; i < 64; ++i)
        show(i & 1 ? "q-high" : "q-low", i / 2, f->in_q[i / 2][i & 1], f->in_q[i / 2][i & 1],
             f->out_q[i / 2][i & 1]);
    fflush(stdout);
    _exit(1);
}

/* One FJCVTZS, checked. Returns Wd as it was calculated. */
static void one(struct thread *t, struct frame *f) {
    uint64_t *const s = &t->rng;
    const unsigned insn = (unsigned)((t->rounds * 5 + t->number * 97) & 1023), d = insn & 31, n = insn >> 5;
    const int eight = (int)(rnd(s) >> 40 & 1);
    for (unsigned i = 0; i < 31; ++i)
        f->in_x[i] = rnd(s);
    for (unsigned i = 0; i < 64; ++i)
        f->in_q[i / 2][i & 1] = rnd(s);
    f->in_q[n][0] = value(s);
    f->in = (struct state){rnd(s) >> 60 << 28, rnd(s) & rnd(s) & kFlags, t->fpcr};

    uint64_t want_x[32], z, flags;
    memcpy(want_x, f->in_x, sizeof(want_x));
    const uint32_t result = expected(f->in_q[n][0], (int)(t->fpcr >> 24 & 1), &z, &flags);
    if (d != 31) want_x[d] = result;
    struct state want = {z << 30, f->in.fpsr | flags, f->in.fpcr};
    const uint64_t exponent = f->in_q[n][0] >> 52 & 0x7ff;
    t->usual += f->in_q[n][0] == 0 || (exponent >= 1023 && exponent <= 1053);

    /* Mistakes on purpose, once in a while. Where it can be, the register itself is wrong and not what is expected of it. */
    uint64_t q_want[2] = {0, 0};
    unsigned q_at = 64;
    if (mistake != kNone && t->rounds > 1000 && rnd(s) % 5000 == 0) {
        const uint64_t r = rnd(s);
        const unsigned other = d == r % 31 ? (d + 1) % 30 : (unsigned)(r % 31);
        const uint64_t bit = 1ull << (r >> 8 & 63);
        switch (mistake) {
        case kWd:
            if (d < 31 && d != 18) want_x[d] ^= 1ull << (r >> 8 & 31);
            break;
        case kHigh:
            if (d < 31 && d != 18) want_x[d] ^= 1ull << (32 + (r >> 8 & 31));
            break;
        case kZ:
            want.nzcv ^= 1ull << 30;
            break;
        case kNzcv:
            want.nzcv ^= 1ull << (r & 1 ? 31 : r & 2 ? 29 : 28);
            break;
        case kFpsrLost:
            f->in.fpsr &= ~(uint64_t)kFlags, want.fpsr |= 2;
            break;
        case kFpsrNew:
            if (!(want.fpsr & 4)) f->in.fpsr |= 4;
            break;
        case kIxc:
            want.fpsr ^= kIXC;
            break;
        case kFpcr:
            f->in.fpcr ^= 1ull << 22;
            break;
        case kX:
            if (other != 18) f->in_x[other] ^= bit;
            break;
        case kX0:
            if (d != r % 8) f->in_x[r % 8] ^= bit;
            break; /* one of those that the fast path stores and loads */
        case kQ:
        case kQHigh:
            q_at = (unsigned)(r % 32 == n ? (n + 1) % 32 : r % 32);
            break;
        default:
            break;
        }
        if (q_at < 64) memcpy(q_want, f->in_q[q_at], 16), f->in_q[q_at][mistake == kQHigh] ^= bit;
    }

    fj_run(f, eight ? (const void *)fj_eight[insn] : (const void *)fj_one[insn]);

    if (q_at < 64) memcpy(f->in_q[q_at], q_want, 16);
    int bad = f->out.nzcv != want.nzcv || f->out.fpsr != want.fpsr || f->out.fpcr != want.fpcr ||
              memcmp(f->in_q, f->out_q, sizeof(f->in_q)) != 0;
    for (unsigned i = 0; i < 31; ++i) {
        if (f->out_x[i] == want_x[i]) continue;
        if (i == 18 && f->out_x[i] == 0)
            ++t->cleared;
        else
            bad = 1;
    }
    if (bad) give_up(t, f, want_x, &want, insn, eight);
}

/* In the middle of whatever the thread does: other values, all registers and flags used, and the result checked. */
static void on_signal(int number) {
    (void)number;
    const pthread_t self = pthread_self();
    for (unsigned i = 0; i < 4; ++i) {
        uint64_t x, nzcv, fpsr, fpcr, z, flags;
        __asm__ volatile("mrs %3, fpcr\n msr fpcr, xzr\n msr fpsr, xzr\n fmov d17, %4\n mov x9, #-1\n .long "
                         "0x1e7e0229\n mov %0, x9\n"
                         "mrs %1, nzcv\n mrs %2, fpsr"
                         : "=&r"(x), "=&r"(nzcv), "=&r"(fpsr), "=&r"(fpcr)
                         : "r"(signal_bits[i])
                         : "x9", "v17", "cc");
        const uint32_t want = expected(signal_bits[i], 0, &z, &flags);
        if (x != want || nzcv != z << 30 || (fpsr & kFlags) != flags) {
            static const char kText[] = "WRONG: FJCVTZS in a signal handler\n";
            (void)!write(1, kText, sizeof(kText) - 1);
            _exit(1);
        }
    }
    for (unsigned i = 0; i < kMaxThreads; ++i)
        if (threads[i].id && pthread_equal(threads[i].id, self))
            atomic_fetch_add_explicit(&threads[i].signals, 1, memory_order_relaxed);
}

static void *work(void *arg) {
    struct thread *const t = arg;
    enum { kBelow = 128 * 1024 }; /* a stack for the signals that come while sp is the frame */
    char *memory = NULL;
    if (posix_memalign((void **)&memory, 16384, kBelow + 16384)) abort();
    memset(memory, 0, kBelow + 16384);
    struct frame *const f = (struct frame *)(memory + kBelow);
    size_t core = 0, last = 0;
    while (!atomic_load_explicit(&stop, memory_order_relaxed)) {
        one(t, f), ++t->rounds;
        if (t->rounds % 32 == 0 && pthread_cpu_number_np(&core) == 0) t->moves += core != last, last = core;
        if (t->number % 4 == 3 && t->rounds % 200 == 0) usleep(50 + (useconds_t)(t->rng >> 57));
    }
    free(memory);
    return NULL;
}

static uint64_t now_ns(void) {
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}
static double nanoseconds_each(void) {
    double best = 1e9;
    for (int k = 0; k < 20; ++k) {
        const uint64_t begin = now_ns();
        for (int i = 0; i < 100; ++i)
            __asm__ volatile("fmov d17, #3.0\n .rept 50\n .long 0x1e7e0229\n .endr" ::: "x9", "v17", "cc");
        const double each = (double)(now_ns() - begin) / 5000;
        if (each < best) best = each;
    }
    return best;
}

/* With FZ, Z of the smallest positive number. */
static int subnormal_sets_z(void) {
    uint64_t nzcv;
    __asm__ volatile("msr fpcr, %1\n fmov d17, %2\n .long 0x1e7e0229\n mrs %0, nzcv\n msr fpcr, xzr"
                     : "=&r"(nzcv)
                     : "r"(1ull << 24), "r"(1ull)
                     : "x9", "v17", "cc");
    return (int)(nzcv >> 30 & 1);
}

int main(int argc, char **argv) {
    const unsigned seconds = argc > 1 ? (unsigned)atoi(argv[1]) : 60;
    const unsigned count = argc > 2 ? (unsigned)atoi(argv[2]) : 16;
    while (argc > 3 && mistake < kMistakeCount && strcmp(argv[3], kMistakes[mistake]) != 0)
        ++mistake;
    if (seconds == 0 || count == 0 || count > kMaxThreads || mistake == kMistakeCount) {
        fprintf(stderr, "fjcvtzs_load [SECONDS [THREADS [MISTAKE]]]\n");
        return 2;
    }
    signal_bits[0] = bits_of(-7), signal_bits[1] = bits_of(1e9 + 0.25), signal_bits[2] = bits_of(-INFINITY),
    signal_bits[3] = bits_of(0x1p31);
    const double each = nanoseconds_each();
    const int emulated = each > 15;
    like_m1 = !emulated && subnormal_sets_z();
    if (like_m1)
        printf("this processor sets Z for a positive subnormal number with FZ, as an M1 does; the "
               "architecture does not\n");
    struct sigaction action = {.sa_handler = on_signal, .sa_flags = SA_RESTART};
    sigaction(SIGUSR1, &action, NULL);
    sigaction(SIGALRM, &action, NULL);
    for (unsigned i = 0; i < count; ++i) {
        threads[i].number = i;
        threads[i].rng = 0x9e3779b97f4a7c15ull * (i + 1) ^ now_ns();
        threads[i].fpcr = (uint64_t)(i & 7) << 22 | (uint64_t)(i >> 3 & 1) << 25; /* rounding, FZ; DN */
        if (pthread_create(&threads[i].id, NULL, work, &threads[i])) return 2;
    }
    sigset_t alarms; /* the timer's signal is for the workers */
    sigemptyset(&alarms), sigaddset(&alarms, SIGALRM);
    pthread_sigmask(SIG_BLOCK, &alarms, NULL);
    const struct itimerval every = {{0, 1000}, {0, 1000}};
    setitimer(ITIMER_REAL, &every, NULL);
    const uint64_t begin = now_ns(), end = begin + seconds * 1000000000ull;
    uint64_t said = begin;
    for (unsigned i = 0; now_ns() < end; i += 2) {
        pthread_kill(threads[i % count & ~1u].id, SIGUSR1);
        usleep(100);
        if (now_ns() - said >= 30000000000ull)
            said += 30000000000ull, printf("%llu s, no mistake yet\n", ULL((said - begin) / 1000000000)),
                fflush(stdout);
    }
    const struct itimerval never = {{0, 0}, {0, 0}};
    setitimer(ITIMER_REAL, &never, NULL);
    atomic_store(&stop, 1);
    uint64_t rounds = 0;
    for (unsigned i = 0; i < count; ++i) {
        const struct thread *t = &threads[i];
        pthread_join(t->id, NULL);
        printf("thread %2u: FPCR %08llx, rounds %llu, wrong 0; by the short way %llu, signals %llu, seen on "
               "another core %llu, x18 cleared %llu\n",
               i, ULL(t->fpcr), ULL(t->rounds), ULL(t->usual), ULL(atomic_load(&t->signals)), ULL(t->moves),
               ULL(t->cleared));
        rounds += t->rounds;
    }
    struct rusage use;
    getrusage(RUSAGE_SELF, &use);
    printf("all: %u s, %llu rounds, wrong 0, %ld switches (%ld forced), one FJCVTZS takes %.1f ns: %s\n",
           seconds, ULL(rounds), use.ru_nvcsw + use.ru_nivcsw, use.ru_nivcsw, each,
           emulated ? "emulated" : "by the processor itself");
    return 0;
}
