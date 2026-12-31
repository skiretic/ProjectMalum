/* mfv3d_iokit.c - libmfv3d backend over IOAccelV3DUserClient (see mfv3d_iokit.h). */
#include "mfv3d_iokit.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <IOKit/IOKitLib.h>
#include <mach/mach.h>

#include "drm-uapi/v3d_drm.h"
#include "iokit_probe.h"

/* A job lists at most as many buffers as the kernel takes: a longer list would run as a v1 job, which does not wait for
 * this client's queued copies. */
_Static_assert(MF_JOB_BOS <= MALUM_JOB_BUFFERS && MF_MAX_JOB_BOS <= MALUM_JOB_BUFFERS_LONG,
               "a render job can be longer than the kernel's buffer list");

static bool iokit_probe(struct mf_iokit *k, FILE *log);

#ifdef MALUM_G77_METAL
#define ACCELERATOR "MalumG77Accelerator"
#else
#define ACCELERATOR "MalumV3DAccelerator"
#endif

bool mf_iokit_open(struct mf_iokit *k, FILE *log) {
    memset(k, 0, sizeof(*k));
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(ACCELERATOR));
    if (!svc) svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceNameMatching(ACCELERATOR));
    if (!svc) {
        if (log) fprintf(log, "iokit: " ACCELERATOR " service unavailable\n");
        return false;
    }
    io_connect_t conn = 0;
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &conn);
    if (kr != KERN_SUCCESS) {
        if (log) fprintf(log, "iokit: IOServiceOpen failed: 0x%x\n", kr);
        IOObjectRelease(svc);
        return false;
    }
    k->service = svc;
    k->conn = conn;
    return iokit_probe(k, log);
}

bool mf_iokit_attach(struct mf_iokit *k, uint32_t conn, FILE *log) {
    memset(k, 0, sizeof(*k));
    k->conn = conn;
    k->borrowed = true;
    return iokit_probe(k, log);
}

static bool iokit_probe(struct mf_iokit *k, FILE *log) {
    if (!malum_probe_gpu(k->conn, &k->info)) {
        if (log) fprintf(log, "iokit: incompatible V3D device or queue ABI\n");
        mf_iokit_close(k);
        return false;
    }
    k->queued_compute = true;
#ifdef MALUM_G77_METAL
    k->wait_timeout_us =
        10000000; /* the kernel ends a job that hangs after 2.25 s; there may be others before it */
#else
    k->wait_timeout_us = 2000000;
#endif
    return true;
}

/* A failed wait: keep what was waited for, and ask the kernel what happened to the job (a failed
 * WAIT_SEQNO itself returns no outputs; kernels without the detail return six words). */
static void note_failed_wait(struct mf_iokit *k, uint64_t seqno, kern_return_t kr, uint64_t waited_ns) {
    struct mf_wait_note *w = &k->last_wait;
    memset(w, 0, sizeof(*w));
    w->seqno = seqno;
    w->kr = (uint32_t)kr;
    w->timeout_us = k->wait_timeout_us;
    w->waited_us = waited_ns / 1000u;
    uint32_t n = MALUM_QUEUE_DETAIL_WORDS;
    if (IOConnectCallScalarMethod(k->conn, MALUM_QUERY_QUEUE, &seqno, 1, w->q, &n) == KERN_SUCCESS)
        w->words = n;
}

void mf_iokit_describe_wait(const struct mf_iokit *k, char *buf, size_t size) {
    if (!size) return;
    buf[0] = 0;
    const struct mf_wait_note *w = &k->last_wait;
    if (!w->seqno) return;
    size_t len = 0;
#define MF_APPEND(...)                                                                                       \
    do {                                                                                                     \
        if (len < size) {                                                                                    \
            const int m = snprintf(buf + len, size - len, __VA_ARGS__);                                      \
            if (m > 0) len += (size_t)m;                                                                     \
        }                                                                                                    \
    } while (0)
    MF_APPEND("; job %llu waited %llu of %u us", (unsigned long long)w->seqno,
              (unsigned long long)w->waited_us, w->timeout_us);
    if (w->words >= MALUM_QUEUE_WORDS)
        MF_APPEND(", queue done %llu sent %llu queued %llu last failed %llu (%llu)",
                  (unsigned long long)w->q[0], (unsigned long long)w->q[1], (unsigned long long)w->q[4],
                  (unsigned long long)w->q[2], (unsigned long long)w->q[3]);
    const uint64_t d = w->words >= MALUM_QUEUE_DETAIL_WORDS ? w->q[MALUM_QUEUE_DETAIL] : 0;
    if (d) {
        const unsigned reason = (unsigned)(d & 0xff), flags = (unsigned)((d >> 16) & 0xffff);
        const uint64_t at = w->q[MALUM_QUEUE_DETAIL + 1], bo = w->q[MALUM_QUEUE_DETAIL + 2];
        MF_APPEND("; GPU: %s after %llu us", malum_fail_name(reason),
                  (unsigned long long)w->q[MALUM_QUEUE_DETAIL + 3]);
        if ((d >> 8) & 0xff) MF_APPEND(" (%u page faults absorbed before)", (unsigned)((d >> 8) & 0xff));
        if (flags & MALUM_FAILF_VA) {
            MF_APPEND(", fault at 0x%08llx", (unsigned long long)at);
            if (flags & (MALUM_FAILF_IN_BO | MALUM_FAILF_PAST_BO | MALUM_FAILF_FREED))
                MF_APPEND(" %s0x%x %s handle %u%s", (flags & MALUM_FAILF_PAST_BO) ? "" : "+",
                          (unsigned)(bo >> 32),
                          (flags & MALUM_FAILF_PAST_BO) ? "past the end of"
                          : (flags & MALUM_FAILF_FREED) ? "into released"
                                                        : "into",
                          (unsigned)bo, (flags & MALUM_FAILF_LISTED) ? "" : " (not in the job's list)");
        } else if (at) {
            MF_APPEND(", list at 0x%08llx%s", (unsigned long long)at,
                      (flags & MALUM_FAILF_MOVING) ? " still moving" : " stuck");
            const unsigned where = (flags >> MALUM_FAILF_WHERE_SHIFT) & MALUM_FAILF_WHERE_MASK;
            if (where)
                MF_APPEND(" in the %s +0x%x (handle %u)", malum_fail_where(where), (unsigned)(bo >> 32),
                          (unsigned)bo);
        }
        MF_APPEND(", ct0cs 0x%x ct1cs 0x%x%s", (unsigned)((d >> 32) & 0xffff), (unsigned)(d >> 48),
                  (flags & MALUM_FAILF_BLOCKED) ? ", reset FAILED"
                  : (flags & MALUM_FAILF_RESET) ? ", GPU reset"
                                                : "");
    }
#undef MF_APPEND
    if (len >= size) buf[size - 1] = 0;
}

/* What the last answers said: every job up to 'done' has retired, and none after 'failed' has failed.
 * 'failed' is written first and read last, so a pair of two answers is only more careful. */
bool mf_iokit_seq_cache;
static uint64_t g_seq_done, g_seq_failed;
static bool seq_known(uint64_t seqno) {
    return mf_iokit_seq_cache && seqno <= __atomic_load_n(&g_seq_done, __ATOMIC_ACQUIRE) &&
           seqno > __atomic_load_n(&g_seq_failed, __ATOMIC_ACQUIRE);
}
static void seq_note(uint64_t done, uint64_t failed) {
    uint64_t had = __atomic_load_n(&g_seq_failed, __ATOMIC_RELAXED);
    while (had < failed && !__atomic_compare_exchange_n(&g_seq_failed, &had, failed, false, __ATOMIC_RELEASE,
                                                        __ATOMIC_RELAXED)) {
    }
    had = __atomic_load_n(&g_seq_done, __ATOMIC_RELAXED);
    while (had < done &&
           !__atomic_compare_exchange_n(&g_seq_done, &had, done, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
    }
}

/* ---- jobcheck (mfv3d_iokit.h) ---- */
#include <mach/mach.h>
#include <pthread.h>
#include <stdio.h>
struct check {
    struct check *next;
    const uint8_t *at;
    size_t bytes, offset;
    const char *kind;
    uint64_t batch, seq;
    pthread_t thread;
    uint8_t copy[];
};
bool mf_check_on;
static void (*g_check_say)(const char *);
static pthread_mutex_t g_check_lock = PTHREAD_MUTEX_INITIALIZER;
static struct check *g_jobchecks;
static uint64_t g_check_jobs, g_check_bytes, g_check_bad, g_check_told_ns, g_check_ram, g_check_ram_bad;

/* Under g_check_lock. True: the memory is as it was. */
static bool check_compare(const struct check *c, const char *when) {
    static uint8_t *now;
    static size_t room;
    if (room < c->bytes) {
        free(now);
        now = malloc(c->bytes);
        room = now ? c->bytes : 0;
        if (!now) return false;
    }
    /* read by the kernel: the memory can be gone, which must not end the program */
    vm_size_t got = 0;
    if (vm_read_overwrite(mach_task_self(), (vm_address_t)c->at, c->bytes, (vm_address_t)now, &got) !=
            KERN_SUCCESS ||
        got != c->bytes) {
        char m[160];
        snprintf(m, sizeof(m), "JOBCHECK CHANGED %s: %s, job %llu, range %zu+%zu is no longer mapped", when,
                 c->kind, (unsigned long long)c->seq, c->offset, c->bytes);
        if (g_check_bad++ < 200 && g_check_say) g_check_say(m);
        return false;
    }
    if (!memcmp(now, c->copy, c->bytes)) return true;
    size_t first = 0, last = 0, n = 0;
    for (size_t i = 0; i < c->bytes; i++)
        if (now[i] != c->copy[i]) {
            if (!n++) first = i;
            last = i;
        }
    if (!n || g_check_bad++ >= 200) return false;
    char m[256];
    snprintf(m, sizeof(m),
             "JOBCHECK CHANGED %s: %s, job %llu batch %llu, range %zu+%zu, %zu bytes in %zu..%zu", when,
             c->kind, (unsigned long long)c->seq, (unsigned long long)c->batch, c->offset, c->bytes, n,
             c->offset + first, c->offset + last);
    if (g_check_say) g_check_say(m);
    return false;
}
/* The comparison through the CPU's cache does not see that the GPU has written over the memory. The lines are dropped here and read
 * again: a difference is something else's write. It does NOT find a line that was never cleaned: civac writes a line that is still dirty
 * to memory first, and a program may not drop a line without that.
 * Only the compositor's own buffers: they stay mapped, and nobody writes them before their job is known to be done. */
static void check_memory(const struct check *c) {
    if (strcmp(c->kind, "compact") && strcmp(c->kind, "vertices") && strcmp(c->kind, "parameters")) return;
    for (uintptr_t p = (uintptr_t)c->at & ~(uintptr_t)63, end = (uintptr_t)c->at + c->bytes; p < end; p += 64)
        __asm__ volatile("dc civac, %0" ::"r"(p));
    __asm__ volatile("dsb sy" ::: "memory");
    g_check_ram++;
    g_check_ram_bad += !check_compare(c, "in RAM when it was done");
}
void mf_check_set(bool on, void (*say)(const char *)) {
    if (on == mf_check_on && !on) return;
    pthread_mutex_lock(&g_check_lock);
    g_check_say = say;
    mf_check_on = on;
    for (struct check *c = on ? NULL : g_jobchecks, *n; c; c = n) {
        n = c->next;
        free(c);
    }
    if (!on) g_jobchecks = NULL;
    const uint64_t now = mf_perf_now_ns();
    if (on && now - g_check_told_ns > 5000000000ull) {
        g_check_told_ns = now;
        char m[200];
        snprintf(m, sizeof(m),
                 "JOBCHECK so far: %llu jobs, %llu MiB compared, %llu changes; %llu ranges read from RAM, "
                 "%llu different",
                 (unsigned long long)g_check_jobs, (unsigned long long)(g_check_bytes >> 20),
                 (unsigned long long)g_check_bad, (unsigned long long)g_check_ram,
                 (unsigned long long)g_check_ram_bad);
        if (say) say(m);
    }
    pthread_mutex_unlock(&g_check_lock);
}
void mf_check_range(uint64_t id, const char *kind, const void *map, uint64_t lo, uint64_t hi) {
    if (!mf_check_on || !map || lo >= hi) return;
    struct check *c = malloc(sizeof(*c) + (size_t)(hi - lo));
    if (!c) return;
    *c = (struct check){.at = (const uint8_t *)map + lo,
                        .bytes = (size_t)(hi - lo),
                        .offset = (size_t)lo,
                        .kind = kind,
                        .batch = id,
                        .thread = pthread_self()};
    memcpy(c->copy, c->at, c->bytes);
    pthread_mutex_lock(&g_check_lock);
    c->next = g_jobchecks;
    g_jobchecks = c;
    pthread_mutex_unlock(&g_check_lock);
}
void mf_check_fold(uint64_t id) {
    if (!mf_check_on) return;
    pthread_mutex_lock(&g_check_lock);
    for (struct check *c = g_jobchecks; c; c = c->next)
        if (!c->seq && !c->batch && pthread_equal(c->thread, pthread_self())) c->batch = id;
    pthread_mutex_unlock(&g_check_lock);
}
void mf_check_sent(uint64_t id, uint64_t seq) {
    if (!mf_check_on) return;
    pthread_mutex_lock(&g_check_lock);
    g_check_jobs++;
    for (struct check *c = g_jobchecks; c; c = c->next)
        if (!c->seq && c->batch == id && (id || pthread_equal(c->thread, pthread_self()))) {
            c->seq = seq;
            check_compare(c, "before it was sent");
        }
    pthread_mutex_unlock(&g_check_lock);
}
/* before anybody hears that these jobs are done */
static void check_done(uint64_t done) {
    if (!mf_check_on) return;
    pthread_mutex_lock(&g_check_lock);
    for (struct check **p = &g_jobchecks, *c; (c = *p);) {
        if (!c->seq || c->seq > done) {
            p = &c->next;
            continue;
        }
        if (check_compare(c, "before it was done")) check_memory(c);
        g_check_bytes += c->bytes;
        *p = c->next;
        free(c);
    }
    pthread_mutex_unlock(&g_check_lock);
}

/* v2: wait for a seqno; true if it retired and did not fail on the GPU. */
#ifdef MALUM_G77_METAL
#include <pthread.h>

#include "gpu_health.h"
static pthread_mutex_t g_health_lock = PTHREAD_MUTEX_INITIALIZER;
static struct gpu_health g_health; /* of the process: all its parts use one GPU */
/* There is something to look at behind the lock: jobs failed, or the GPU is off. Asked for each draw. */
static bool g_health_matters;
static void health_changed(void) { /* with the lock */
    __atomic_store_n(&g_health_matters, g_health.off || g_health.gone || g_health.on_trial, __ATOMIC_RELEASE);
}
bool mf_iokit_force_off; /* for tests */
bool mf_iokit_gpu_off(void) {
    if (mf_iokit_force_off) return true;
    if (!__atomic_load_n(&g_health_matters, __ATOMIC_ACQUIRE)) return false;
    pthread_mutex_lock(&g_health_lock);
    const bool off = gpu_health_off(&g_health, mf_perf_now_ns());
    health_changed();
    pthread_mutex_unlock(&g_health_lock);
    return off;
}
static void note_job(uint64_t seqno, bool worked) {
    if (worked && !__atomic_load_n(&g_health_matters, __ATOMIC_ACQUIRE)) return;
    pthread_mutex_lock(&g_health_lock);
    if (worked)
        gpu_health_worked(&g_health);
    else
        (void)gpu_health_failed(&g_health, seqno, mf_perf_now_ns());
    health_changed();
    pthread_mutex_unlock(&g_health_lock);
}
static void note_refused(kern_return_t kr) {
    if (kr != kIOReturnOffline) return;
    pthread_mutex_lock(&g_health_lock);
    g_health.gone = true;
    health_changed();
    pthread_mutex_unlock(&g_health_lock);
}
#else
static void note_refused(kern_return_t kr) {
    (void)kr;
}
bool mf_iokit_gpu_off(void) {
    return false;
}
static void note_job(uint64_t seqno, bool worked) {
    (void)seqno, (void)worked;
}
#endif

static bool v2_wait(struct mf_iokit *k, uint64_t seqno) {
    uint64_t in[3] = {seqno, k->wait_timeout_us, MALUM_WAIT_RELEASE}, out[5] = {0};
    uint32_t no = 5;
    if (seq_known(seqno)) return true;
    MF_STALL(MF_STALL_GPU, 0);
    const uint64_t t0 = mf_perf_now_ns();
    kern_return_t kr =
        IOConnectCallScalarMethod(k->conn, MALUM_WAIT_SEQNO, in, k->queued_compute ? 3 : 2, out, &no);
    const uint64_t waited_ns = mf_perf_now_ns() - t0;
    mf_perf_record_kcall(MF_PERF_K_WAIT, waited_ns, 0);
    mf_waitstat_add(MF_WAIT_OTHER, waited_ns);
    if (kr != KERN_SUCCESS) {
        k->last_kr = kr;
        note_failed_wait(k, seqno, kr, waited_ns);
        note_job(seqno, false);
        return false;
    }
    if (out[2] == seqno) {       /* last_failed */
        k->last_kr = 0xe00002ca; /* kIOReturnIOError, as v1 reports a GPU failure */
        note_failed_wait(k, seqno, (kern_return_t)0xe00002ca, waited_ns);
        note_job(seqno, false);
        return false;
    }
    if (no >= 3) {
        check_done(out[0]);
        seq_note(out[0], out[2]);
    }
    note_job(seqno, true);
    return true;
}

void mf_iokit_close(struct mf_iokit *k) {
    if (k->conn && !k->borrowed) IOServiceClose(k->conn);
    if (k->service) IOObjectRelease(k->service);
    k->conn = k->service = 0;
}

bool mf_iokit_cache_sync(struct mf_iokit *k, const struct mf_bo *bo) {
    const uint64_t t0 = mf_perf_now_ns();
    uint64_t h = bo->handle;
    kern_return_t kr = IOConnectCallScalarMethod(k->conn, MALUM_SYNC_BUFFER, &h, 1, NULL, NULL);
    mf_perf_record_sync(mf_perf_now_ns() - t0, (bo->size && bo->size != ~0u) ? (uint64_t)bo->size : 0, 0, 1,
                        0);
    if (kr != KERN_SUCCESS) k->last_kr = kr;
    return kr == KERN_SUCCESS;
}

static bool g_clean_ranges = true, g_clean_reads = true;
static int g_clean_kernel; /* 0: not asked yet, 1: knows ranges and read-only buffers, 2: does not */
static struct mf_clean_total g_clean[MF_CLEAN_CALLERS];
void mf_iokit_set_cleaning(bool ranges, bool reads) {
    __atomic_store_n(&g_clean_ranges, ranges, __ATOMIC_RELAXED);
    __atomic_store_n(&g_clean_reads, reads, __ATOMIC_RELAXED);
}
static bool clean_kernel(uint32_t conn) {
    int known = __atomic_load_n(&g_clean_kernel, __ATOMIC_RELAXED);
    if (!known) {
        /* no buffer has handle 0: a kernel that takes ranges looks for it, one that does not refuses the inputs */
        const uint64_t in[3] = {0, 1, 1};
        known = IOConnectCallScalarMethod(conn, MALUM_SYNC_BUFFER, in, 3, NULL, NULL) == kIOReturnNotFound
                    ? 1
                    : 2;
        __atomic_store_n(&g_clean_kernel, known, __ATOMIC_RELAXED);
    }
    return known == 1;
}
/* Whether the kernel leaves buffers alone that this side has cleaned (MALUM_JOB_CLEAN). */
static int g_takes_clean; /* 0: not asked yet, 1: yes, 2: no */
bool mf_iokit_user_clean = true;
bool mf_iokit_takes_clean(struct mf_iokit *k) {
    if (!__atomic_load_n(&mf_iokit_user_clean, __ATOMIC_RELAXED)) return false;
    int known = k ? __atomic_load_n(&g_takes_clean, __ATOMIC_RELAXED) : 2;
    if (!known) {
        const uint64_t in[4] = {0};
        known = IOConnectCallScalarMethod(k->conn, MALUM_SYNC_BUFFER, in, 4, NULL, NULL) == kIOReturnNotFound
                    ? 1
                    : 2;
        __atomic_store_n(&g_takes_clean, known, __ATOMIC_RELAXED);
    }
    return known == 1;
}
/* How many buffers a render job can name. */
static int g_long_jobs; /* 0: not asked yet, 1: MALUM_JOB_BUFFERS_LONG, 2: MALUM_JOB_BUFFERS */
bool mf_iokit_long_jobs = true;
uint32_t mf_iokit_job_bos(struct mf_iokit *k) {
    if (!mf_iokit_long_jobs) return MF_JOB_BOS;
    int known = k ? __atomic_load_n(&g_long_jobs, __ATOMIC_RELAXED) : 2;
    if (!known) {
        const uint64_t in[5] = {0};
        known = IOConnectCallScalarMethod(k->conn, MALUM_SYNC_BUFFER, in, 5, NULL, NULL) == kIOReturnNotFound
                    ? 1
                    : 2;
        __atomic_store_n(&g_long_jobs, known, __ATOMIC_RELAXED);
    }
    return known == 1 ? MF_MAX_JOB_BOS : MF_JOB_BOS;
}
#if MALUM_GRAPHICS_DIAGNOSTICS
#include <dlfcn.h>
static void (*g_clean_told)(const void *,
                            size_t); /* the simulator (tests/g77/iokit_host.cpp) wants to know, too */
__attribute__((constructor)) static void find_simulator(void) {
    g_clean_told = (void (*)(const void *, size_t))dlsym(RTLD_DEFAULT, "host_clean_lines");
}
#endif
/* No kernel call: a program may clean what it has mapped. The lines stay valid, for the next job in this memory.
 * What was pushed is in memory only after mf_iokit_lines_done(): one barrier serves all buffers of a job. */
__attribute__((weak)) void mf_iokit_push_lines(const void *at,
                                               size_t bytes) { /* weak: tests on the host have theirs */
#if MALUM_GRAPHICS_DIAGNOSTICS
    if (g_clean_told) g_clean_told(at, bytes);
#endif
    for (uintptr_t p = (uintptr_t)at & ~(uintptr_t)63, end = (uintptr_t)at + bytes; p < end; p += 64)
        __asm__ volatile("dc cvac, %0" ::"r"(p));
}
__attribute__((weak)) void mf_iokit_lines_done(void) {
    __asm__ volatile("dsb sy" ::: "memory");
}
void mf_iokit_clean_lines(const void *at, size_t bytes) {
    mf_iokit_push_lines(at, bytes);
    mf_iokit_lines_done();
}

bool mf_iokit_cleans_reads(void) {
    return __atomic_load_n(&g_clean_reads, __ATOMIC_RELAXED);
}
void mf_clean_totals(struct mf_clean_total out[MF_CLEAN_CALLERS]) {
    for (unsigned i = 0; i < MF_CLEAN_CALLERS; i++) {
        out[i].calls = __atomic_load_n(&g_clean[i].calls, __ATOMIC_RELAXED);
        out[i].ns = __atomic_load_n(&g_clean[i].ns, __ATOMIC_RELAXED);
        out[i].bytes = __atomic_load_n(&g_clean[i].bytes, __ATOMIC_RELAXED);
    }
}
uint32_t mf_iokit_clean(uint32_t conn, uint32_t handle, uint32_t va, uint32_t bytes,
                        enum mf_clean_caller who) {
    MF_STALL(MF_STALL_CLEAN, bytes);
    const uint64_t t0 = mf_perf_now_ns(), in[3] = {handle, va, bytes};
    const bool range = bytes && __atomic_load_n(&g_clean_ranges, __ATOMIC_RELAXED) && clean_kernel(conn);
    kern_return_t kr = IOConnectCallScalarMethod(conn, MALUM_SYNC_BUFFER, in, range ? 3 : 1, NULL, NULL);
    if (range && kr != KERN_SUCCESS) /* a range the kernel does not take is no reason to clean nothing */
        kr = IOConnectCallScalarMethod(conn, MALUM_SYNC_BUFFER, in, 1, NULL, NULL);
    __atomic_add_fetch(&g_clean[who].calls, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&g_clean[who].ns, mf_perf_now_ns() - t0, __ATOMIC_RELAXED);
    if (range) __atomic_add_fetch(&g_clean[who].bytes, bytes, __ATOMIC_RELAXED);
    return (uint32_t)kr;
}

int mf_iokit_create(uint32_t conn, uint64_t bytes, const char *kind, uint64_t out[3], uint32_t *count) {
#ifdef MALUM_G77_METAL
    static _Atomic bool plain; /* an older kernel takes no kind */
    if (kind && !plain) {
        const uint64_t in[2] = {bytes, malum_buffer_kind(kind)};
        uint32_t n = *count;
        const kern_return_t kr = IOConnectCallScalarMethod(conn, MALUM_CREATE_BUFFER, in, 2, out, &n);
        if (kr != kIOReturnBadArgument) return *count = n, kr;
        const kern_return_t again =
            IOConnectCallScalarMethod(conn, MALUM_CREATE_BUFFER, &bytes, 1, out, count);
        if (again == KERN_SUCCESS) plain = true;
        return again;
    }
#endif
    (void)kind;
    return IOConnectCallScalarMethod(conn, MALUM_CREATE_BUFFER, &bytes, 1, out, count);
}

static bool io_bo_alloc_ex(void *ctx, uint32_t size, const char *name, bool need_map, struct mf_bo *out) {
    struct mf_iokit *k = ctx;
    uint64_t o[3] = {0};
    uint32_t oc = 3;
    mf_iokit_before_buffers(k->conn);
    kern_return_t kr = mf_iokit_create(k->conn, size, name, o, &oc);
    if (kr != KERN_SUCCESS || oc < 3 || !o[0] || o[1] > 0xffffffffull) {
        k->last_kr = kr;
        return false;
    }
    out->handle = (uint32_t)o[0];
    out->offset = (uint32_t)o[1];
    /* Our size, not the kernel's rounded one: everything we encode (e.g. QMS)
    * stays inside what we asked for. */
    out->size = size;
    if (need_map) {
        mach_vm_address_t addr = 0;
        mach_vm_size_t msize = 0;
        /* The cache mode MUST be passed here: IOUserClient::mapClientMemory64
       * replaces the cache bits chosen by clientMemoryForType (the kext picks
       * kIOMapCopybackCache) with the caller's. Without it the BO is mapped as
       * Device/uncached memory and memset/memcpy (DC ZVA, unaligned or SIMD
       * stores) take alignment faults - the first Pi run died in __bzero here.
       * The stand-in maps its BOs the same way (metal/renderer/resources.h). */
        kr = IOConnectMapMemory64(k->conn, (uint32_t)o[0], mach_task_self(), &addr, &msize,
                                  kIOMapAnywhere | kIOMapCopybackCache);
        if (kr != KERN_SUCCESS || !addr || msize < size) {
            k->last_kr = kr;
            uint64_t h = o[0];
            IOConnectCallScalarMethod(k->conn, malum_request(k->conn, MALUM_RELEASE_BUFFER), &h, 1, NULL,
                                      NULL);
            return false;
        }
        out->map = (void *)(uintptr_t)addr;
        out->no_sync = false;
        memset(out->map, 0, size);
    } else {
        /* GPU-only BO: never CPU-mapped, so the kext leaves cpu_mapped=false (D4
       * skips it automatically) and already zeroed+cleaned its pages on creation. */
        out->map = NULL;
        out->no_sync = true;
    }
    k->live_bos++;
    return true;
}

static bool io_bo_alloc(void *ctx, uint32_t size, const char *name, struct mf_bo *out) {
    return io_bo_alloc_ex(ctx, size, name, true, out);
}

static bool io_bo_sync(void *ctx, const struct mf_bo *bo) {
    return mf_iokit_cache_sync((struct mf_iokit *)ctx, bo);
}

static void io_bo_free(void *ctx, struct mf_bo *bo) {
    struct mf_iokit *k = ctx;
    if (bo->map)
        IOConnectUnmapMemory64(k->conn, bo->handle, mach_task_self(), (mach_vm_address_t)(uintptr_t)bo->map);
    uint64_t h = bo->handle;
    IOConnectCallScalarMethod(k->conn, malum_request(k->conn, MALUM_RELEASE_BUFFER), &h, 1, NULL, NULL);
    bo->map = NULL;
    k->live_bos--;
}

/* CPU caches: BOs are mapped cacheable (the kernel picks kIOMapCopybackCache).
 * Before a job: clean+invalidate every BO the job references, so the GPU sees
 * CPU writes and no dirty line can later overwrite GPU output. After: the same
 * again, so CPU reads see GPU writes (lines are clean, so clean is a no-op). */
static bool sync_handles(struct mf_iokit *k, const uint32_t *handles, const struct mf_touch *touch,
                         uint32_t n, const uint64_t *nosync_mask, enum mf_clean_caller who) {
    bool ok = true;
    uint64_t sync_ns = 0;
    uint32_t calls = 0, skipped = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (!handles[i]) continue;
        if (mf_bo_marked(nosync_mask, i)) {
            skipped++;
            continue;
        }
        const uint64_t t0 = mf_perf_now_ns();
        const kern_return_t kr = (kern_return_t)mf_iokit_clean(k->conn, handles[i], touch ? touch[i].va : 0,
                                                               touch ? touch[i].bytes : 0, who);
        sync_ns += mf_perf_now_ns() - t0;
        calls++;
        if (kr != KERN_SUCCESS) {
            k->last_kr = kr;
            ok = false;
        }
    }
    if (calls || skipped) mf_perf_record_sync(sync_ns, 0, 0, calls, skipped);
    return ok;
}
static bool sync_after(struct mf_iokit *k, const struct mf_submit_cl *s) {
    uint64_t leave[MF_BO_MASK];
    for (uint32_t i = 0; i < MF_BO_MASK; i++)
        leave[i] = s->bo_nosync_mask[i] | s->bo_reads_mask[i];
    return sync_handles(k, s->bo_handles, NULL, s->bo_handle_count, leave, MF_CLEAN_RENDER);
}

/* ---- job census ----
 * In a traced frame every queued job runs alone: the queue is empty when it is submitted, and it has
 * retired before the submit returns. The time in between is the job's own. */
static bool census_drain(struct mf_iokit *k) {
    if (!mf_perf_tracing()) return false;
    k->census_us = k->census_bin_us = 0;
    const uint64_t end = mf_perf_now_ns() + 30000000ull; /* another client may keep the queue busy */
    for (;;) {
        uint64_t q[MALUM_QUEUE_WORDS] = {0};
        uint32_t n = MALUM_QUEUE_WORDS;
        if (IOConnectCallScalarMethod(k->conn, MALUM_QUERY_QUEUE, NULL, 0, q, &n) != KERN_SUCCESS || n < 2)
            return false;
        if (q[0] >= q[1]) return true;
        if (mf_perf_now_ns() > end) return false;
        const struct timespec nap = {0, 50000};
        nanosleep(&nap, NULL);
    }
}

/* The caller still waits for the job as usual (a retired job's wait returns at once), so failures and
 * cache maintenance take their normal course. */
static void census_wait(struct mf_iokit *k, uint64_t seqno, uint64_t t0) {
    uint64_t in[2] = {seqno, k->wait_timeout_us}, out[5] = {0};
    uint32_t no = 5;
    (void)IOConnectCallScalarMethod(k->conn, MALUM_WAIT_SEQNO, in, 2, out, &no);
    k->census_us = (uint32_t)((mf_perf_now_ns() - t0) / 1000u);
}

/* Binning writes only the job's own tile lists and tile state, which nothing reads any more. */
static void census_bin(struct mf_iokit *k, const struct mf_submit_cl *s) {
    if (s->bcl_end <= s->bcl_start) return;
    const MalumClJob req = {.bcl_start = s->bcl_start,
                            .bcl_end = s->bcl_end,
                            .rcl_start = s->rcl_start,
                            .rcl_end = s->rcl_start,
                            .qma = s->qma,
                            .qms = s->qms,
                            .qts = s->qts};
    uint64_t us = 0;
    uint32_t oc = 1;
    if (IOConnectCallMethod(k->conn, MALUM_SUBMIT_CL, NULL, 0, &req, sizeof(req), &us, &oc, NULL, NULL) ==
        KERN_SUCCESS)
        k->census_bin_us = (uint32_t)us;
}

/* Waits until half of the queued jobs have ended, whoever sent them: the queue is shared by all clients, and the
 * GPU still has work while the next jobs arrive. A failed job is up to its own client. False: no progress. */
static bool wait_for_room(struct mf_iokit *k) {
    uint64_t q[MALUM_QUEUE_WORDS] = {0}; /* [0] completed, [1] submitted */
    uint32_t n = MALUM_QUEUE_WORDS;
    if (IOConnectCallScalarMethod(k->conn, MALUM_QUERY_QUEUE, NULL, 0, q, &n) != KERN_SUCCESS || n < 2)
        return false;
    if (q[1] <= q[0]) return true;
    MF_STALL(MF_STALL_GPU, 0);
    const uint64_t in[2] = {q[0] + (q[1] - q[0] + 1) / 2, k->wait_timeout_us}, t0 = mf_perf_now_ns();
    uint64_t out[5];
    uint32_t no = 5;
    const kern_return_t kr = IOConnectCallScalarMethod(k->conn, MALUM_WAIT_SEQNO, in, 2, out, &no);
    const uint64_t waited_ns = mf_perf_now_ns() - t0;
    mf_perf_record_kcall(MF_PERF_K_WAIT, waited_ns, 0);
    mf_waitstat_add(MF_WAIT_QUEUE_FULL, waited_ns);
    return kr == KERN_SUCCESS || kr == kIOReturnIOError;
}

/* Submits one job, waiting while the queue is full: a refused job is missing from the picture. Without
 * mf_iokit_wait_room, as before: one more attempt, after this client's own last job if it has one. */
bool mf_iokit_wait_room = true;
static uint64_t g_seq_sent;
bool mf_iokit_flush_between;
static bool v2_wait(struct mf_iokit *k, uint64_t seqno);
/* "jobahead": nobody sends the next job before this one is done. mf_iokit_flush_between: the GPU's caches are emptied, too. The kernel does
 * that when a buffer goes (FLUSH_MEM), so a small one comes and goes; of the MMU's translations only those near it are dropped. */
static void wait_alone(struct mf_iokit *k, uint64_t seq) {
    (void)v2_wait(k, seq);
    if (!__atomic_load_n(&mf_iokit_flush_between, __ATOMIC_RELAXED)) return;
    uint64_t in = 4096, o[3] = {0};
    uint32_t n = 3;
    if (IOConnectCallScalarMethod(k->conn, MALUM_CREATE_BUFFER, &in, 1, o, &n) == KERN_SUCCESS && n && o[0])
        IOConnectCallScalarMethod(k->conn, malum_request(k->conn, MALUM_RELEASE_BUFFER), o, 1, NULL, NULL);
}
uint64_t mf_iokit_last_sent(void) {
    return __atomic_load_n(&g_seq_sent, __ATOMIC_ACQUIRE);
}
bool mf_iokit_buffers_wait;
void mf_iokit_before_buffers(uint32_t conn) {
    if (!mf_iokit_buffers_wait) return;
    const uint64_t in[2] = {mf_iokit_last_sent(), 1000000};
    uint64_t out[5];
    uint32_t no = 5;
    if (in[0]) (void)IOConnectCallScalarMethod(conn, MALUM_WAIT_SEQNO, in, 2, out, &no);
}
static kern_return_t submit_queued(struct mf_iokit *k, uint32_t method, const void *request, size_t bytes,
                                   uint64_t *seqno) {
    uint64_t start = 0; /* of the wait for room */
    if (mf_iokit_gpu_off()) return kIOReturnOffline;
    MF_STALL(MF_STALL_QUEUE, 0);
    for (unsigned attempt = 0;; attempt++) {
        uint32_t oc = 1;
        *seqno = 0;
        const kern_return_t kr = IOConnectCallMethod(k->conn, malum_request(k->conn, method), NULL, 0,
                                                     request, bytes, seqno, &oc, NULL, NULL);
        note_refused(kr);
        if (kr == KERN_SUCCESS) {
            uint64_t had = __atomic_load_n(&g_seq_sent, __ATOMIC_RELAXED);
            while (had < *seqno && !__atomic_compare_exchange_n(&g_seq_sent, &had, *seqno, false,
                                                                __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
            }
        }
        if (kr != kIOReturnBusy) return kr;
        mf_perf_record_kcall(MF_PERF_K_BUSY, 0, 0);
        if (mf_iokit_wait_room) {
            const uint64_t now = mf_perf_now_ns();
            if (!start) start = now;
            if (now - start >= (uint64_t)k->wait_timeout_us * 1000u || !wait_for_room(k)) return kr;
        } else {
            if (attempt || !k->last_seqno) return kr;
            MF_WAIT_SCOPE(MF_WAIT_QUEUE_FULL);
            (void)v2_wait(k, k->last_seqno);
        }
    }
}

int mf_iokit_marked;
enum { SPARE_BYTES = 32 << 20 };
static struct {
    uint64_t jobs, buffers, bytes, unknown, failed;
} g_marked;
/* its handle, and in *va where it is; 0: none */
static uint64_t spare_buffer(uint32_t conn, uint64_t *va) {
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    static uint32_t of;
    static uint64_t handle, at;
    pthread_mutex_lock(&lock);
    if (of != conn) {
        uint64_t in = SPARE_BYTES, o[3] = {0};
        uint32_t n = 3;
        handle = IOConnectCallScalarMethod(conn, MALUM_CREATE_BUFFER, &in, 1, o, &n) == KERN_SUCCESS && n >= 2
                     ? o[0]
                     : 0;
        at = o[1];
        of = conn;
    }
    const uint64_t h = handle;
    *va = at;
    pthread_mutex_unlock(&lock);
    return h;
}
static void sync_marked(struct mf_iokit *k, const uint32_t *handles, const uint32_t *bytes, uint32_t n,
                        const uint64_t *marked) {
    const int how = __atomic_load_n(&mf_iokit_marked, __ATOMIC_RELAXED);
    if (!how) return;
    uint64_t at = 0;
    const uint64_t spare = how == 2 ? spare_buffer(k->conn, &at) : 0;
    __atomic_add_fetch(&g_marked.jobs, 1, __ATOMIC_RELAXED);
    for (uint32_t i = 0; i < n; i++) {
        if (!mf_bo_marked(marked, i) || !handles[i]) continue;
        bool ok = true;
        if (how == 1) {
            const uint64_t h = handles[i];
            ok = IOConnectCallScalarMethod(k->conn, MALUM_SYNC_BUFFER, &h, 1, NULL, NULL) == KERN_SUCCESS;
        } else {
            for (uint32_t left = bytes[i]; left && ok;) { /* in parts: the spare one can be smaller */
                const uint32_t part = left < SPARE_BYTES ? left : SPARE_BYTES;
                const uint64_t in[3] = {spare, at, part};
                ok = spare &&
                     IOConnectCallScalarMethod(k->conn, MALUM_SYNC_BUFFER, in, 3, NULL, NULL) == KERN_SUCCESS;
                left -= part;
            }
        }
        __atomic_add_fetch(ok ? &g_marked.buffers : &g_marked.failed, 1, __ATOMIC_RELAXED);
        if (ok) __atomic_add_fetch(&g_marked.bytes, bytes[i], __ATOMIC_RELAXED);
        if (!bytes[i]) __atomic_add_fetch(&g_marked.unknown, 1, __ATOMIC_RELAXED);
    }
}
void mf_marked_tell(void (*say)(const char *), uint64_t others) {
    static uint64_t told, seen;
    const int how = __atomic_load_n(&mf_iokit_marked, __ATOMIC_RELAXED);
    const uint64_t now = mf_perf_now_ns();
    if ((!how && others == seen) || now - __atomic_load_n(&told, __ATOMIC_RELAXED) < 5000000000ull) return;
    __atomic_store_n(&told, now, __ATOMIC_RELAXED);
    seen = others;
    char m[300];
    /* bisect_dock.sh keeps the last line with JOBCHECK and "so far" */
    snprintf(
        m, sizeof(m),
        "JOBCHECK so far: %s, %llu jobs, %llu marked buffers, %llu MiB, %llu of unknown size, %llu failed; "
        "%llu times clean although another texture of the surface was written",
        how == 1   ? "syncall"
        : how == 2 ? "syncother"
                   : "marked buffers left alone",
        (unsigned long long)g_marked.jobs, (unsigned long long)g_marked.buffers,
        (unsigned long long)(g_marked.bytes >> 20), (unsigned long long)g_marked.unknown,
        (unsigned long long)g_marked.failed, (unsigned long long)others);
    if (say) say(m);
}

bool mf_iokit_job_ahead = true;
bool mf_poison_heaps;
void mf_poison(void *at, size_t bytes) {
    uint32_t *w = at;
    for (size_t i = 0; i < bytes / 4; i++)
        w[i] = 0x7fc00000;
    for (uintptr_t p = (uintptr_t)at & ~(uintptr_t)63; p < (uintptr_t)at + bytes; p += 64)
        __asm__ volatile("dc civac, %0" ::"r"(p));
    __asm__ volatile("dsb sy" ::: "memory");
}
uint64_t mf_iokit_submit_cl_async(struct mf_iokit *k, const struct mf_submit_cl *s,
                                  bool *out_need_post_sync) {
    if (out_need_post_sync) *out_need_post_sync = false;
    k->last_wait.seqno = 0; /* an error message must not describe an earlier wait */
    const bool more = s->bo_handle_count > MALUM_JOB_BUFFERS;
    if (s->bo_handle_count > (more ? mf_iokit_job_bos(k) : MALUM_JOB_BUFFERS)) return 0;
    MalumQueuedClLong r2;
    const size_t bytes = more
                             ? offsetof(MalumQueuedClLong, bo_handles) + s->bo_handle_count * sizeof(uint32_t)
                             : sizeof(MalumQueuedCl);
    memset(&r2, 0, bytes);
    r2.cl = (MalumClJob){.bcl_start = s->bcl_start,
                         .bcl_end = s->bcl_end,
                         .rcl_start = s->rcl_start,
                         .rcl_end = s->rcl_end,
                         .qma = s->qma,
                         .qms = s->qms,
                         .qts = s->qts};
    sync_marked(k, s->bo_handles, s->bo_bytes, s->bo_handle_count, s->bo_nosync_mask);
    if (mf_iokit_takes_clean(k)) {
        r2.flags = MALUM_JOB_CACHE_SYNC | MALUM_JOB_MARKS_READS | MALUM_JOB_MARKS_CLEAN;
        bool pushed = false;
        for (uint32_t i = 0; i < s->bo_handle_count; i++) {
            const bool clean = mf_bo_marked(s->bo_nosync_mask, i);
            if (s->bo_filled[i] && !clean) mf_iokit_push_lines(s->bo_filled[i], s->bo_used[i]), pushed = true;
            /* both can be true: the kernel counts who writes into a picture that is on the panel */
            r2.bo_handles[i] = s->bo_handles[i] | (s->bo_filled[i] || clean ? MALUM_JOB_CLEAN : 0) |
                               (mf_bo_marked(s->bo_reads_mask, i) ? MALUM_JOB_READS : 0);
        }
        if (pushed) mf_iokit_lines_done(); /* before the kernel hears of the job */
    } else if (s->prefer_userspace_sync) {
        /* Pre-sync only the non-nosync BOs (skipping pre-synced large textures like big_cache);
       * still pass the full bo_handles[] list so the kernel pins every BO during execution. */
        if (!sync_handles(k, s->bo_handles, NULL, s->bo_handle_count, s->bo_nosync_mask, MF_CLEAN_RENDER))
            return 0;
        r2.flags = 0;
        if (out_need_post_sync) *out_need_post_sync = true;
    } else {
        r2.flags = MALUM_JOB_CACHE_SYNC;
    }
    r2.bo_count = s->bo_handle_count;
    if (!(r2.flags & MALUM_JOB_MARKS_CLEAN))
        memcpy(r2.bo_handles, s->bo_handles, s->bo_handle_count * sizeof(uint32_t));
    if (r2.flags && !(r2.flags & MALUM_JOB_MARKS_CLEAN) && clean_kernel(k->conn)) {
        r2.flags |= MALUM_JOB_MARKS_READS;
        for (uint32_t i = 0; i < r2.bo_count; i++)
            if (mf_bo_marked(s->bo_reads_mask, i)) r2.bo_handles[i] |= MALUM_JOB_READS;
    }
    const bool census = census_drain(k);
    uint64_t seq = 0;
    const uint64_t t0 = mf_perf_stamp();
    const kern_return_t kr = submit_queued(k, MALUM_SUBMIT_CL2, &r2, bytes, &seq);
    mf_perf_record_kcall(MF_PERF_K_CL_SUBMIT, mf_perf_stamp() - t0, 0);
    if (kr != KERN_SUCCESS || !seq) {
        k->last_kr = kr;
        return 0;
    }
    k->last_seqno = seq;
    if (!mf_iokit_job_ahead) wait_alone(k, seq); /* who asks for the job later gets its result again */
    if (census) {
        census_wait(k, seq, t0);
        census_bin(k, s);
    }
    return seq;
}

bool mf_iokit_wait_seqno(struct mf_iokit *k, uint64_t seqno) {
    return v2_wait(k, seqno);
}

bool mf_iokit_finish_cl(struct mf_iokit *k, const struct mf_submit_cl *s, uint64_t seqno, bool post) {
    if (!mf_iokit_wait_seqno(k, seqno)) return false;
    return !post || sync_after(k, s);
}

uint64_t mf_iokit_submit_tfu_async(struct mf_iokit *k, const struct mf_submit_tfu *s) {
    MalumQueuedTfu r2;
    memset(&r2, 0, sizeof(r2));
    for (uint32_t i = 0; i < 4; i++) {
        if (!s->bo_handles[i]) continue;
        /* Nobody waits for this job, so nobody could sync its output afterwards. */
        if (!(s->bo_post_nosync_mask & (1u << i))) return 0;
        r2.bo_handles[r2.bo_count++] = s->bo_handles[i];
    }
    /* The source's CPU writes precede this call. Lines an earlier queued job
     * writes are already clean (its own pre-sync), so cleaning them now
     * cannot overwrite its output. */
    if (!sync_handles(k, s->bo_handles, NULL, 4, &(const uint64_t){s->bo_pre_nosync_mask}, MF_CLEAN_TILING))
        return 0;
    r2.tfu = (MalumTfuJob){
        .icfg = s->icfg,
        .iia = s->iia,
        .iis = s->iis,
        .ica = s->ica,
        .iua = s->iua,
        .ioa = s->ioa,
        .ios = s->ios,
        .ioc = s->v71_ioc,
        .coef = {s->coef[0], s->coef[1], s->coef[2], s->coef[3]},
    };
    const bool census = census_drain(k);
    uint64_t seq = 0;
    const uint64_t t0 = mf_perf_now_ns();
    const kern_return_t kr = submit_queued(k, MALUM_SUBMIT_TFU2, &r2, sizeof(r2), &seq);
    mf_perf_record_kcall(MF_PERF_K_TFU, mf_perf_now_ns() - t0, 0);
    if (kr != KERN_SUCCESS || !seq) {
        k->last_kr = kr;
        return 0;
    }
    k->last_seqno = seq;
    if (census) census_wait(k, seq, t0);
    return seq;
}

static bool io_submit_cl(void *ctx, const struct mf_submit_cl *s) {
    struct mf_iokit *k = ctx;
    if (s->bo_handle_count <= mf_iokit_job_bos(k)) {
        struct timespec t0, t1;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        bool need_post = false;
        MF_WAIT_SCOPE(MF_WAIT_SYNC_CL);
        uint64_t seq = mf_iokit_submit_cl_async(k, s, &need_post);
        if (!seq) return false;
        bool ok = mf_iokit_finish_cl(k, s, seq, need_post);
        clock_gettime(CLOCK_MONOTONIC, &t1);
        k->last_job_us = (uint64_t)(t1.tv_sec - t0.tv_sec) * 1000000u + (t1.tv_nsec - t0.tv_nsec) / 1000;
        mf_perf_record_kcall(MF_PERF_K_CL_SYNC, k->last_job_us * 1000u, 0);
        return ok;
    }
    if (!sync_handles(k, s->bo_handles, NULL, s->bo_handle_count, s->bo_nosync_mask, MF_CLEAN_RENDER))
        return false;
    MalumClJob req = {
        .bcl_start = s->bcl_start,
        .bcl_end = s->bcl_end,
        .rcl_start = s->rcl_start,
        .rcl_end = s->rcl_end,
        .qma = s->qma,
        .qms = s->qms,
        .qts = s->qts,
    };
    uint64_t us = 0;
    uint32_t oc = 1;
    const uint64_t t0 = mf_perf_now_ns();
    kern_return_t kr =
        IOConnectCallMethod(k->conn, MALUM_SUBMIT_CL, NULL, 0, &req, sizeof(req), &us, &oc, NULL, NULL);
    mf_perf_record_kcall(MF_PERF_K_CL_SYNC, mf_perf_now_ns() - t0, kr == KERN_SUCCESS ? us : 0);
    mf_waitstat_add(MF_WAIT_SYNC_CL, mf_perf_now_ns() - t0);
    k->last_job_us = us;
    if (kr != KERN_SUCCESS) {
        k->last_kr = kr;
        return false;
    }
    return sync_after(k, s);
}

static bool io_submit_tfu(void *ctx, const struct mf_submit_tfu *s) {
    struct mf_iokit *k = ctx;
    if (!sync_handles(k, s->bo_handles, NULL, 4, &(const uint64_t){s->bo_pre_nosync_mask}, MF_CLEAN_TILING))
        return false;
    MalumTfuJob req = {
        .icfg = s->icfg,
        .iia = s->iia,
        .iis = s->iis,
        .ica = s->ica,
        .iua = s->iua,
        .ioa = s->ioa,
        .ios = s->ios,
        .ioc = s->v71_ioc,
        .coef = {s->coef[0], s->coef[1], s->coef[2], s->coef[3]},
    };
    uint64_t us = 0;
    uint32_t oc = 1;
    const uint64_t t0 = mf_perf_now_ns();
    kern_return_t kr =
        IOConnectCallMethod(k->conn, MALUM_SUBMIT_TFU, NULL, 0, &req, sizeof(req), &us, &oc, NULL, NULL);
    mf_perf_record_kcall(MF_PERF_K_TFU, mf_perf_now_ns() - t0, kr == KERN_SUCCESS ? us : 0);
    mf_waitstat_add(MF_WAIT_SYNC_TFU, mf_perf_now_ns() - t0);
    k->last_job_us = us;
    if (kr != KERN_SUCCESS) {
        k->last_kr = kr;
        return false;
    }
    return sync_handles(k, s->bo_handles, NULL, 4, &(const uint64_t){s->bo_post_nosync_mask},
                        MF_CLEAN_TILING);
}

static bool io_submit_csd(void *ctx, const struct mf_submit_csd *s) {
    struct mf_iokit *k = ctx;
    k->last_wait.seqno = 0;
    k->csd_seqno = 0;
    if (!sync_handles(k, s->bo_handles, s->bo_touch, s->bo_handle_count,
                      &(const uint64_t){s->bo_pre_nosync_mask}, MF_CLEAN_COMPUTE_BEFORE))
        return false;
    sync_marked(k, s->bo_handles, s->bo_bytes, s->bo_handle_count, &(const uint64_t){s->bo_pre_nosync_mask});
    MalumCsdJob req;
    memcpy(req.cfg, s->cfg, sizeof(req.cfg));
    req.cfg7 = s->cfg7;
    uint64_t us = 0;
    uint32_t oc = 1;
    const uint64_t t0 = mf_perf_now_ns();
    kern_return_t kr;
#ifdef MALUM_G77_METAL
    const bool queue = true; /* that kernel has no other way */
#else
    const bool queue = k->render_pending || k->csd_queue;
#endif
    if (queue && k->queued_compute) {
        // The CSD scratch arena is reused between slices. The first slice can
        // run beside an independent render, then must retire before reuse.
        MalumQueuedCsd q = {.csd = req, .bo_count = s->bo_handle_count};
        if (!q.bo_count || q.bo_count > MALUM_JOB_BUFFERS) return false;
        memcpy(q.bo_handles, s->bo_handles, q.bo_count * sizeof(q.bo_handles[0]));
        uint64_t seq = 0;
        const uint64_t ahead = k->render_pending ? mf_iokit_last_sent() : 0;
        kr = submit_queued(k, MALUM_SUBMIT_CSD2, &q, sizeof(q), &seq);
        bool later = k->csd_async && kr == KERN_SUCCESS && seq;
        for (uint32_t i = 0; i < s->bo_handle_count && later; i++)
            later = !s->bo_handles[i] || mf_skip_pre_sync(s->bo_post_nosync_mask, i);
        if (later) {
            k->last_seqno = k->csd_seqno = seq;
            if (!mf_iokit_job_ahead) wait_alone(k, seq);
            mf_perf_record_kcall(MF_PERF_K_CSD, mf_perf_now_ns() - t0, 0);
            return true;
        }
        if (kr == KERN_SUCCESS) {
            MF_WAIT_SCOPE(MF_WAIT_COMPUTE);
            /* the time of this job alone, as it decides how large the next slice is */
            uint64_t from = t0;
            if (ahead) {
                (void)v2_wait(k, ahead); /* who asks for that job gets its result again */
                from = mf_perf_now_ns();
            }
            if (!seq || !mf_iokit_wait_seqno(k, seq)) return false;
            k->last_seqno = seq;
            us = (mf_perf_now_ns() - from) / 1000;
        }
    } else {
        kr = IOConnectCallMethod(k->conn, MALUM_SUBMIT_CSD, NULL, 0, &req, sizeof(req), &us, &oc, NULL, NULL);
        mf_waitstat_add(MF_WAIT_COMPUTE, mf_perf_now_ns() - t0);
    }
    mf_perf_record_kcall(MF_PERF_K_CSD, mf_perf_now_ns() - t0, kr == KERN_SUCCESS ? us : 0);
    k->last_job_us = us;
    if (kr != KERN_SUCCESS) {
        k->last_kr = kr;
        return false;
    }
    return sync_handles(k, s->bo_handles, s->bo_touch, s->bo_handle_count,
                        &(const uint64_t){s->bo_post_nosync_mask}, MF_CLEAN_COMPUTE_AFTER);
}

static bool io_wait_idle(void *ctx) {
    (void)ctx; /* submits are synchronous */
    return true;
}

static bool io_get_param(void *ctx, uint32_t param, uint64_t *value) {
    struct mf_iokit *k = ctx;
    switch (param) {
    case DRM_V3D_PARAM_V3D_UIFCFG:
        return false;
    case DRM_V3D_PARAM_V3D_HUB_IDENT1:
        *value = k->info.hub_ident1;
        return true;
    case DRM_V3D_PARAM_V3D_HUB_IDENT2:
        *value = k->info.hub_ident2;
        return true;
    case DRM_V3D_PARAM_V3D_HUB_IDENT3:
        *value = k->info.hub_ident3;
        return true;
    case DRM_V3D_PARAM_V3D_CORE0_IDENT0:
        *value = k->info.core_ident0;
        return true;
    case DRM_V3D_PARAM_V3D_CORE0_IDENT1:
        *value = k->info.core_ident1;
        return true;
    case DRM_V3D_PARAM_V3D_CORE0_IDENT2:
        *value = k->info.core_ident2;
        return true;
    case DRM_V3D_PARAM_SUPPORTS_TFU:
    case DRM_V3D_PARAM_SUPPORTS_CSD:
    case DRM_V3D_PARAM_SUPPORTS_CACHE_FLUSH:
        *value = 1;
        return true;
    default:
        return false;
    }
}

const struct mf_backend_ops mf_iokit_ops = {
    .bo_alloc = io_bo_alloc,
    .bo_alloc_ex = io_bo_alloc_ex,
    .bo_free = io_bo_free,
    .bo_sync = io_bo_sync,
    .submit_cl = io_submit_cl,
    .submit_tfu = io_submit_tfu,
    .submit_csd = io_submit_csd,
    .wait_idle = io_wait_idle,
    .get_param = io_get_param,
};
