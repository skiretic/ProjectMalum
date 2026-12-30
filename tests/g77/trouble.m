/* SPDX-License-Identifier: MIT */
/* trouble: a program harms the GPU on purpose, while the desktop and a second client of this program use it. Its own jobs have to
 * fail, everybody else's have to end well, with their values written. For the device, with malum_gpu=7 and malum_gpu_apps=2.
 *   trouble fault [COUNT]                    jobs that write to an address without memory (20), each with a good one behind it
 *   trouble hang PLUGIN.bundle|- [COUNT]     kernels that never end (3; the plug-in switches the GPU off after 4 in a minute); "-": the system's own device
 *   trouble try PLUGIN.bundle|-              the same kernel, told to end at once: does it run at all?
 * Exit code 0: as expected. The kernel's log says more: status and address of each failed job, resets, the desktop's failed jobs.
 * Software GPU (fault and try only, a kernel without an end would never come back): link iokit_host or libhostgpu.dylib. */
#import <Foundation/Foundation.h>
#include <IOKit/IOKitLib.h>
#import <Metal/Metal.h>
#include <mach/mach.h>
#include <pthread.h>
#include <time.h>
#include <unistd.h>

#include "g77_desc.h"
#include "v3d_jobs.h"

@interface NSObject (Plugin)
- (id)initWithAcceleratorPort:(mach_port_t)port;
@end

static uint64_t now_us(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000; }

/* ---- a client of the driver, without Metal: jobs that write one value ---- */
enum { JOBS = 8, OUT = 4096, GOOD = 0, GONE = 1 };
static const uint64_t kNowhere = 0x5a0000000000ull; /* all buffers are below 4 GiB */
struct client {
    io_connect_t connection;
    uint32_t handle, va;
    volatile uint8_t *at;
};
static kern_return_t client_open(struct client *c) {
    memset(c, 0, sizeof(*c));
    io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("MalumG77Accelerator"));
    if (!s) s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceNameMatching("MalumG77Accelerator"));
    if (!s) return kIOReturnNoDevice;
    kern_return_t r = IOServiceOpen(s, mach_task_self(), 0, &c->connection);
    IOObjectRelease(s);
    if (r) return r;
    const uint64_t bytes = 16384;
    uint64_t made[3] = {0};
    uint32_t n = 3;
    mach_vm_address_t at = 0;
    mach_vm_size_t size = 0;
    r = IOConnectCallScalarMethod(c->connection, MALUM_CREATE_BUFFER, &bytes, 1, made, &n);
    if (!r) r = IOConnectMapMemory64(c->connection, (uint32_t)made[0], mach_task_self(), &at, &size, kIOMapAnywhere);
    c->handle = (uint32_t)made[0], c->va = (uint32_t)made[1], c->at = (volatile uint8_t *)at;
    return r;
}
static void client_close(struct client *c) {
    const uint64_t handle = c->handle;
    IOConnectCallScalarMethod(c->connection, MALUM_RELEASE_BUFFER, &handle, 1, NULL, NULL);
    IOServiceClose(c->connection);
}
static kern_return_t client_sync(struct client *c) {
    const uint64_t handle = c->handle;
    return IOConnectCallScalarMethod(c->connection, MALUM_SYNC_BUFFER, &handle, 1, NULL, NULL);
}
/* Job i writes value. The buffer goes to memory with client_sync() before the job is sent. */
static void client_write(struct client *c, unsigned i, int gone, uint32_t value) {
    uint32_t job[32] = {0};
    g77_job_header(job, G77_JOB_WRITE_VALUE, 1, 0, 0, 0, 0);
    g77_write_value(job, G77_WRITE_U32, gone ? kNowhere : c->va + OUT + 64 * i, value);
    memcpy((void *)(c->at + 128 * i), job, sizeof(job));
    *(volatile uint32_t *)(c->at + OUT + 64 * i) = 0;
}
static kern_return_t client_send(struct client *c, unsigned i, uint64_t *number) {
    MalumQueuedCsd q = {.bo_count = 1};
    q.csd.cfg[0] = c->va + 128 * i;
    q.bo_handles[0] = c->handle;
    uint32_t n = 1;
    return IOConnectCallMethod(c->connection, MALUM_SUBMIT_CSD2, NULL, 0, &q, sizeof(q), number, &n, NULL, NULL);
}
static kern_return_t client_wait(struct client *c, uint64_t number) {
    const uint64_t in[2] = {number, 10000000};
    uint64_t out[MALUM_QUEUE_WORDS];
    uint32_t n = MALUM_QUEUE_WORDS;
    return IOConnectCallScalarMethod(c->connection, MALUM_WAIT_SEQNO, in, 2, out, &n);
}
static int client_has(struct client *c, unsigned i, uint32_t value) {
    return client_sync(c) == kIOReturnSuccess && *(volatile uint32_t *)(c->at + OUT + 64 * i) == value;
}

/* ---- somebody else: a client of its own, always with several jobs in the queue ---- */
static struct {
    volatile int stop;
    unsigned jobs, failed, wrong, refused;
    uint64_t longest_us;
} other;
static void *others_work(void *unused) {
    (void)unused;
    struct client c;
    if (client_open(&c)) return other.refused++, NULL;
    for (uint32_t round = 1; !other.stop; round++) {
        uint64_t number[JOBS] = {0}, start = now_us();
        for (unsigned i = 0; i < JOBS; i++) client_write(&c, i, GOOD, round * JOBS + i);
        client_sync(&c);
        for (unsigned i = 0; i < JOBS; i++)
            if (client_send(&c, i, &number[i])) number[i] = 0, other.refused++;
        for (unsigned i = 0; i < JOBS; i++) {
            if (!number[i]) continue;
            other.jobs++;
            if (client_wait(&c, number[i])) other.failed++;
            else if (!client_has(&c, i, round * JOBS + i)) other.wrong++;
        }
        if (now_us() - start > other.longest_us) other.longest_us = now_us() - start;
    }
    client_close(&c);
    return NULL;
}
static pthread_t other_thread;
static void other_starts(void) {
    pthread_create(&other_thread, NULL, others_work, NULL);
    usleep(200000);
}
static int other_ends(void) {
    usleep(200000);
    other.stop = 1;
    pthread_join(other_thread, NULL);
    const int bad = !other.jobs || other.failed || other.wrong || other.refused;
    printf("%s the other client: %u jobs, %u failed, %u done without their value, %u refused; longest round %llu us\n",
           bad ? "FAIL" : "ok  ", other.jobs, other.failed, other.wrong, other.refused, other.longest_us);
    return bad;
}

/* ---- fault ---- */
static int simulated(struct client *c) {
    MalumGpuInfo info;
    size_t size = sizeof(info);
    return !IOConnectCallStructMethod(c->connection, MALUM_GPU_INFO, NULL, 0, &info, &size) &&
           info.hub_ident1 == MALUM_G77_SIMULATED;
}
static int fault(int count) {
    unsigned not_failed = 0, good_failed = 0, refused = 0, after = 0;
    uint64_t longest = 0;
    int bad = 0;
    struct client c;
    other_starts();
    for (int k = 0; k < count; k++) {
        /* A client with eight failed jobs gets no more: a new one for every four. */
        if (k % 4 == 0 && client_open(&c)) return printf("FAIL no client\n"), other_ends(), 1;
        uint64_t a = 0, b = 0, start = now_us();
        client_write(&c, 0, GONE, 1), client_write(&c, 1, GOOD, 1000 + k);
        client_sync(&c);
        if (client_send(&c, 0, &a) || client_send(&c, 1, &b)) refused++;
        else {
            not_failed += client_wait(&c, a) != kIOReturnIOError;
            if (now_us() - start > longest) longest = now_us() - start;
            good_failed += client_wait(&c, b) != kIOReturnSuccess || !client_has(&c, 1, 1000 + k);
        }
        if (k % 4 == 3 || k == count - 1) client_close(&c);
        usleep(20000);
    }
    bad |= not_failed || good_failed || refused;
    printf("%s %d faults: %u did not fail, %u good jobs behind them went wrong, %u refused; longest %llu us\n",
           bad ? "FAIL" : "ok  ", count, not_failed, good_failed, refused, longest);
    if (!client_open(&c)) { /* one that does not stop */
        uint64_t a = 0;
        client_write(&c, 0, GONE, 1), client_sync(&c);
        kern_return_t r = kIOReturnSuccess;
        for (; after < 12 && !(r = client_send(&c, 0, &a)); after++) client_wait(&c, a);
        if (simulated(&c)) printf("     no limit for a client on the software GPU\n");
        else {
            const int wrong = after != 8 || r != kIOReturnOffline;
            printf("%s a client with %u failed jobs is told %#x (8 and %#x expected)\n", wrong ? "FAIL" : "ok  ", after, r, kIOReturnOffline);
            bad |= wrong;
        }
        client_close(&c);
    }
    return bad | other_ends();
}

/* ---- hang ---- */
static NSString *const source = @"#include <metal_stdlib>\nusing namespace metal;\n"
                                 "kernel void wait(device atomic_uint *a[[buffer(0)]], uint i[[thread_position_in_grid]]) {\n"
                                 "    uint turns = 0;\n"
                                 "    while (atomic_load_explicit(&a[0], memory_order_relaxed) == 0) turns++;\n"
                                 "    atomic_store_explicit(&a[1 + i], turns + 7, memory_order_relaxed);\n"
                                 "}\n";
static int hang(const char *plugin, int count, int ends) {
    setenv("MALUM_G77_APP", "1", 0);
    @autoreleasepool {
        id<MTLDevice> d = nil;
        if (strcmp(plugin, "-")) {
            NSBundle *b = [NSBundle bundleWithPath:@(plugin)];
            if (![b load]) return printf("no plug-in %s\n", plugin), 2;
            d = [[b.principalClass alloc]
                initWithAcceleratorPort:IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("IOAccelerator"))];
        } else
            d = MTLCreateSystemDefaultDevice();
        if (!d) return printf("no device\n"), 2;
        printf("%s\n", d.name.UTF8String);
        NSError *e = nil;
        id<MTLLibrary> l = [d newLibraryWithSource:source options:nil error:&e];
        id<MTLFunction> f = [l newFunctionWithName:@"wait"];
        id<MTLComputePipelineState> p = f ? [d newComputePipelineStateWithFunction:f error:&e] : nil;
        if (!p) return printf("no kernel: %s\n", e.localizedDescription.UTF8String), 2;
        id<MTLCommandQueue> q = [d newCommandQueue];
        int bad = 0;
        if (!ends) other_starts();
        for (int k = 0; k < count; k++) {
            id<MTLBuffer> flag = [d newBufferWithLength:4096 options:0];
            uint32_t *words = flag.contents;
            memset(words, 0, 4096);
            words[0] = ends;
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLComputeCommandEncoder> c = [cb computeCommandEncoder];
            [c setComputePipelineState:p];
            [c setBuffer:flag offset:0 atIndex:0];
            [c dispatchThreads:MTLSizeMake(4, 1, 1) threadsPerThreadgroup:MTLSizeMake(4, 1, 1)];
            [c endEncoding];
            const uint64_t start = now_us();
            [cb commit];
            [cb waitUntilCompleted];
            const uint64_t us = now_us() - start;
            /* A quarter of two seconds, then the stop; with a reset an eighth of that limit more, and what waits before it. */
            const int wrong = ends ? cb.status != MTLCommandBufferStatusCompleted || words[1] != 7 || words[4] != 7
                                   : cb.status != MTLCommandBufferStatusError || us < 400000 || us > 2000000;
            printf("%s kernel %d: status %lu after %llu us%s%s\n", wrong ? "FAIL" : "ok  ", k + 1, (unsigned long)cb.status, us,
                   cb.error ? ", " : "", cb.error ? cb.error.localizedDescription.UTF8String : "");
            bad |= wrong;
            if (!ends) sleep(3); /* the plug-in leaves the GPU alone after failures in a row */
        }
        return ends ? bad : bad | other_ends();
    }
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    int r = 2;
    if (argc > 1 && !strcmp(argv[1], "fault")) r = fault(argc > 2 ? atoi(argv[2]) : 20);
    else if (argc > 2 && !strcmp(argv[1], "hang")) r = hang(argv[2], argc > 3 ? atoi(argv[3]) : 3, 0);
    else if (argc > 2 && !strcmp(argv[1], "try")) r = hang(argv[2], 1, 1);
    else printf("trouble fault [COUNT] | hang PLUGIN.bundle|- [COUNT] | try PLUGIN.bundle|-\n");
    printf("%s\n", r ? "FAILED" : "all as expected");
    return r;
}
