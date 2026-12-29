/* SPDX-License-Identifier: MIT */
/* Counts how often objc_msgSend jumps to address 0 because it read half of a new method cache entry (drivers/experimental/mt6893/mt6893_objc_cache.hpp).
 * For macOS on the handheld, not part of the suite: with malum_objc_tear=0 there should be some, without it none.
 *
 * One thread empties the method cache of a class again and again; three send it eight messages each round, so that they
 * read the entries while another thread writes them. A jump to 0 is caught, counted if the registers show a cache hit,
 * and the message is sent again.
 *
 *   clang -O2 -fno-objc-arc -framework Foundation tests/mt6893_objc_tear.m -o objc_tear; ./objc_tear [seconds, default 20] */
#import <Foundation/Foundation.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <sys/ucontext.h>
#include <unistd.h>

extern void _objc_flush_caches(Class cls);

@interface Target : NSObject
@end
#define EIGHT(M) M(a) M(b) M(c) M(d) M(e) M(f) M(g) M(h)
@implementation Target
#define METHOD(n)                                                                                            \
    -(long)tear_##n : (long)x {                                                                              \
        return x + 1;                                                                                        \
    }
EIGHT(METHOD)
@end

#define READERS 3
static Target *target;
static atomic_bool stop;
static atomic_long jumps, other;
static struct {
    _Alignas(128) long messages, wrong;
} counts[READERS];

static void at_zero(int sig, siginfo_t *info, void *context) {
    (void)info;
    __auto_type ss = &((ucontext_t *)context)->uc_mcontext->__ss;
    const bool hit = __darwin_arm_thread_state64_get_pc(*ss) == 0 && ss->__x[17] == 0 &&
                     ss->__x[9] == ss->__x[1] && ss->__x[0] == (uint64_t)target;
    if (!hit) {
        atomic_fetch_add(&other, 1);
        signal(sig, SIG_DFL); /* a real crash, with its report */
        return;
    }
    atomic_fetch_add(&jumps, 1);
    /* The arguments and the return address are as they were at the call. */
    __darwin_arm_thread_state64_set_pc_fptr(*ss, (void *)objc_msgSend);
}

static void *reader(void *arg) {
    const long me = (long)arg;
    long messages = 0, wrong = 0;
    while (!atomic_load_explicit(&stop, memory_order_relaxed)) {
#define SEND(n) wrong += [target tear_##n:messages] != messages + 1, ++messages;
        EIGHT(SEND)
    }
    counts[me].messages = messages;
    counts[me].wrong = wrong;
    return NULL;
}

int main(int argc, char **argv) {
    const int seconds = argc > 1 ? atoi(argv[1]) : 20;
    if (seconds < 1 || seconds > 600) return 2;
    alarm((unsigned)seconds + 10u); /* never left behind */
    target = [Target new];
    struct sigaction action = {.sa_sigaction = at_zero, .sa_flags = SA_SIGINFO};
    sigaction(SIGSEGV, &action, NULL);
    sigaction(SIGBUS, &action, NULL);
    pthread_t threads[READERS];
    for (long i = 0; i < READERS; ++i)
        if (pthread_create(&threads[i], NULL, reader, (void *)i) != 0) return 2;
    long flushes = 0;
    const uint64_t end = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + (uint64_t)seconds * NSEC_PER_SEC;
    while (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) < end) {
        _objc_flush_caches([Target class]);
        ++flushes;
        for (volatile int wait = (int)(flushes & 255); wait > 0; --wait) {
        }
    }
    atomic_store(&stop, true);
    long messages = 0, wrong = 0;
    for (int i = 0; i < READERS; ++i) {
        pthread_join(threads[i], NULL);
        messages += counts[i].messages;
        wrong += counts[i].wrong;
    }
    printf("caches emptied %ld, messages %ld, wrong results %ld, jumps to 0: %ld, other faults %ld\n",
           flushes, messages, wrong, atomic_load(&jumps), atomic_load(&other));
    return jumps != 0 || wrong != 0 || other != 0;
}
