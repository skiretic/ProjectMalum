/* SPDX-License-Identifier: MIT */
/* queue_order: does the work of one command queue run in Metal's order, and one command buffer after the other, when several threads
 * commit? The order is that of -enqueue, or of -commit for a command buffer that was not enqueued.
 *   enqueued    two are enqueued, the second is committed first: it has to wait for the first
 *   threads     24 are enqueued in order and committed by four threads in any order; the result depends on the order
 *   scratch     four threads commit work that passes a value through one shared buffer: nobody else's work may come in between
 *   pictures    the same with a shared picture that is drawn and then copied
 *   handlers    completed handlers commit the next one, enqueued
 *   early       a commit returns before the GPU is done, also with -enqueue, and the handlers run in order
 *   waits       threads wait for command buffers that others commit; the handlers have run by then
 *   events      two queues take turns through a shared event, with and without -enqueue
 *   other queue a completed handler commits on another queue, enqueued, and waits for it there
 *   dropped     every third enqueued one is let go while threads commit the others (ours, too)
 *   thrown away an enqueued one that is let go without a commit does not hold up the rest (ours: Metal does not promise it)
 *   queue_order PLUGIN.bundle|- [ROUNDS]     "-": the system's own device
 * For the software GPU: link build/g77/host/libhostgpu.dylib. For the device: -DDEVICE -framework IOKit. */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <mach/mach.h>
#include <pthread.h>
#include <unistd.h>
#ifdef DEVICE
#include <IOKit/IOKitLib.h>
static mach_port_t host_service(void) { return IOServiceGetMatchingService(0, IOServiceMatching("IOAccelerator")); }
#else
mach_port_t host_service(void);
#endif
@interface NSObject (Plugin)
- (id)initWithAcceleratorPort:(mach_port_t)port;
@end
enum { THREADS = 4, CHAIN = 24, WORDS = 1024, SIDE = 32 };
static NSString *const src = @"#include <metal_stdlib>\nusing namespace metal;\n"
    "kernel void chain(device uint *a[[buffer(0)]], constant uint &n[[buffer(1)]], uint i[[thread_position_in_grid]]){a[i]=a[i]*3+n;}\n"
    "kernel void put(device uint *a[[buffer(0)]], constant uint &n[[buffer(1)]], uint i[[thread_position_in_grid]]){a[i]=n+i;}\n"
    "vertex float4 corner(uint i[[vertex_id]]){return float4(i==1?3:-1,i==2?3:-1,0,1);}\n"
    "fragment float4 slow(constant uint &n[[buffer(0)]]){float x=0.5;for(uint i=0;i<n;i++)x=fract(x*1.7+0.1);return float4(x);}\n"
    "kernel void take(device const uint *a[[buffer(0)]], device uint *b[[buffer(1)]], uint i[[thread_position_in_grid]]){b[i]=a[i];}\n";
static id<MTLDevice> d;
static id<MTLCommandQueue> q;
static id<MTLComputePipelineState> chain, put, take;
static id<MTLRenderPipelineState> slow;
static id<MTLBuffer> scratch;
static id<MTLTexture> picture;
static int bad, rounds = 40;
static void verdict(const char *what, int wrong, int of) {
    bad += wrong != 0;
    printf("%s %s: %d of %d wrong\n", wrong ? "FAIL" : "ok  ", what, wrong, of);
}
static void kernel(id<MTLCommandBuffer> cb, id<MTLComputePipelineState> p, id<MTLBuffer> a, id<MTLBuffer> b, uint32_t n) {
    id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
    [e setComputePipelineState:p];
    [e setBuffer:a offset:0 atIndex:0];
    if (b) [e setBuffer:b offset:0 atIndex:1];
    else [e setBytes:&n length:4 atIndex:1];
    [e dispatchThreads:MTLSizeMake(WORDS, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
    [e endEncoding];
}
static int over(id<MTLCommandBuffer> cb) { /* polls: waiting must not be what makes it run */
    for (int i = 0; i < 5000 && cb.status < MTLCommandBufferStatusCompleted; i++) usleep(1000);
    return cb.status == MTLCommandBufferStatusCompleted;
}
static id<MTLBuffer> words(void) { return [[d newBufferWithLength:WORDS * 4 options:0] autorelease]; }

static void enqueued(void) {
    int early = 0, wrong = 0;
    for (int r = 0; r < rounds; r++) @autoreleasepool {
        id<MTLBuffer> a = words(); uint32_t *v = a.contents;
        for (int i = 0; i < WORDS; i++) v[i] = 1;
        id<MTLCommandBuffer> x = [q commandBuffer], y = [q commandBuffer];
        kernel(x, chain, a, nil, 1); kernel(y, chain, a, nil, 2);
        [x enqueue]; [y enqueue];
        [y commit]; usleep(2000);
        early += y.status >= MTLCommandBufferStatusCompleted;
        [x commit];
        int ok = over(x) & over(y);
        for (int i = 0; i < WORDS; i++) ok &= v[i] == 14; /* the other way round: 16 */
        wrong += !ok;
    }
    verdict("enqueued, the later one done before the first is committed", early, rounds);
    verdict("enqueued, results", wrong, rounds);
}

static id<MTLCommandBuffer> list[CHAIN];
static _Atomic int next;
static int mixed[CHAIN];
static void *commits(void *unused) { @autoreleasepool { for (int i; (i = next++) < CHAIN;) [list[mixed[i]] commit]; } return NULL; }
static void threads(void) {
    int wrong = 0; unsigned seed = 1;
    for (int r = 0; r < rounds; r++) @autoreleasepool {
        id<MTLBuffer> a = words(); uint32_t *v = a.contents, want = 1; pthread_t t[THREADS];
        for (int i = 0; i < WORDS; i++) v[i] = 1;
        for (int i = 0; i < CHAIN; i++) {
            list[i] = [q commandBuffer]; kernel(list[i], chain, a, nil, (uint32_t)i); [list[i] enqueue];
            want = want * 3 + (uint32_t)i; mixed[i] = i;
        }
        for (int i = CHAIN - 1; i > 0; i--) { const int j = (int)(rand_r(&seed) % (unsigned)(i + 1)), m = mixed[i]; mixed[i] = mixed[j]; mixed[j] = m; }
        next = 0;
        for (int i = 0; i < THREADS; i++) pthread_create(&t[i], NULL, commits, NULL);
        for (int i = 0; i < THREADS; i++) pthread_join(t[i], NULL);
        int ok = 1;
        for (int i = 0; i < CHAIN; i++) ok &= over(list[i]);
        for (int i = 0; i < WORDS; i++) ok &= v[i] == want;
        wrong += !ok;
    }
    verdict("threads, chains", wrong, rounds);
}

static _Atomic int mixes;
static int drawn; /* pictures instead of buffers */
static void *passes(void *number) {
    for (int r = 0; r < rounds; r++) @autoreleasepool {
        const uint32_t n = (uint32_t)(((intptr_t)number + 1) << 24 | r << 12);
        id<MTLBuffer> out = [[d newBufferWithLength:SIDE * SIDE * 4 options:0] autorelease]; /* as large as WORDS */
        id<MTLCommandBuffer> cb = [q commandBuffer];
        if (drawn) {
            MTLRenderPassDescriptor *p = [MTLRenderPassDescriptor renderPassDescriptor];
            p.colorAttachments[0].texture = picture; p.colorAttachments[0].loadAction = MTLLoadActionClear; p.colorAttachments[0].storeAction = MTLStoreActionStore;
            p.colorAttachments[0].clearColor = MTLClearColorMake((r & 255) / 255., ((intptr_t)number + 1) / 255., 0, 1);
            [[cb renderCommandEncoderWithDescriptor:p] endEncoding];
            id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
            [e copyFromTexture:picture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(SIDE, SIDE, 1) toBuffer:out destinationOffset:0
                destinationBytesPerRow:SIDE * 4 destinationBytesPerImage:SIDE * SIDE * 4];
            [e endEncoding];
        } else {
            kernel(cb, put, scratch, nil, n); kernel(cb, take, scratch, out, 0);
        }
        [cb commit]; [cb waitUntilCompleted];
        int ok = cb.status == MTLCommandBufferStatusCompleted; const uint32_t *v = out.contents;
        const uint32_t color = 0xff000000u | (uint32_t)((intptr_t)number + 1) << 8 | (uint32_t)(r & 255);
        for (int i = 0; i < WORDS; i++) ok &= v[i] == (drawn ? color : n + (uint32_t)i);
        mixes += !ok;
    }
    return NULL;
}
static void shared(const char *what, int pictures) {
    pthread_t t[THREADS]; mixes = 0; drawn = pictures;
    for (intptr_t i = 0; i < THREADS; i++) pthread_create(&t[i], NULL, passes, (void *)i);
    for (int i = 0; i < THREADS; i++) pthread_join(t[i], NULL);
    verdict(what, mixes, THREADS * rounds);
}

static _Atomic int left;
static id<MTLBuffer> steps;
static void step(uint32_t n) {
    id<MTLCommandBuffer> cb = [q commandBuffer]; kernel(cb, chain, steps, nil, n); [cb enqueue];
    [cb addCompletedHandler:^(id<MTLCommandBuffer> x) { if (n + 1 < CHAIN) step(n + 1); left--; }];
    [cb commit];
}
static void handlers(void) {
    int wrong = 0;
    for (int r = 0; r < rounds / 4 + 1; r++) @autoreleasepool {
        uint32_t want = 1; steps = words(); uint32_t *v = steps.contents;
        for (int i = 0; i < WORDS; i++) v[i] = 1;
        for (uint32_t i = 0; i < CHAIN; i++) want = want * 3 + i;
        left = CHAIN; step(0);
        for (int i = 0; i < 5000 && left > 0; i++) usleep(1000);
        int ok = left == 0;
        for (int i = 0; i < WORDS; i++) ok &= v[i] == want;
        wrong += !ok;
    }
    verdict("handlers", wrong, rounds / 4 + 1);
}
static void draw(id<MTLCommandBuffer> cb, uint32_t loops) {
    MTLRenderPassDescriptor *p = [MTLRenderPassDescriptor renderPassDescriptor];
    p.colorAttachments[0].texture = picture; p.colorAttachments[0].loadAction = MTLLoadActionClear; p.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:p];
    [e setRenderPipelineState:slow]; [e setFragmentBytes:&loops length:4 atIndex:0]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e endEncoding];
}
static _Atomic int turn, disorder;
static void early(int enqueue) {
    int late = 0; turn = disorder = 0; id<MTLSharedEvent> done = [d newSharedEvent]; double longest = 0;
    for (int r = 0; r < rounds; r++) @autoreleasepool {
        id<MTLCommandBuffer> cb = [q commandBuffer]; draw(cb, 3000); [cb encodeSignalEvent:done value:r + 1];
        if (enqueue) [cb enqueue];
        [cb addCompletedHandler:^(id<MTLCommandBuffer> x) { if (turn++ != r || done.signaledValue < r + 1 || x.status != MTLCommandBufferStatusCompleted) disorder++; }];
        const double t0 = CFAbsoluteTimeGetCurrent();
        [cb commit]; late += cb.status >= MTLCommandBufferStatusCompleted;
        if (r % 4 < 2) longest = MAX(longest, CFAbsoluteTimeGetCurrent() - t0); /* two are under way at most, the next one waits */
        if (r % 4 == 3) [cb waitUntilCompleted];
    }
    for (int i = 0; i < 5000 && turn < rounds; i++) usleep(1000);
    printf("     %d of %d commits returned early, the first two of four within %.1f ms\n", rounds - late, rounds, longest * 1e3); [done release];
    verdict(enqueue ? "early, enqueued" : "early", late > rounds / 2, 1);
    verdict(enqueue ? "early, enqueued, handlers in order" : "early, handlers in order", disorder + (turn != rounds), rounds);
}

static _Atomic int committed[CHAIN], ran[CHAIN];
static void *commits_told(void *unused) { @autoreleasepool { for (int i; (i = next++) < CHAIN;) { const int m = mixed[i]; [list[m] commit]; committed[m] = 1; } } return NULL; }
static void *waiter(void *number) {
    for (int i = (int)(intptr_t)number; i < CHAIN; i += THREADS) {
        while (!committed[i]) usleep(50);
        [list[i] waitUntilCompleted];
        if (list[i].status != MTLCommandBufferStatusCompleted) mixes++;
    }
    return NULL;
}
static void waits(void) {
    int wrong = 0; unsigned seed = 7;
    for (int r = 0; r < rounds; r++) @autoreleasepool {
        id<MTLBuffer> a = words(); uint32_t *v = a.contents, want = 1; pthread_t t[2 * THREADS];
        for (int i = 0; i < WORDS; i++) v[i] = 1;
        for (int i = 0; i < CHAIN; i++) {
            list[i] = [q commandBuffer]; if (i % 3 == 0) draw(list[i], 500);
            kernel(list[i], chain, a, nil, (uint32_t)i); [list[i] enqueue]; want = want * 3 + (uint32_t)i; mixed[i] = i; committed[i] = ran[i] = 0;
            [list[i] addCompletedHandler:^(id<MTLCommandBuffer> x) { usleep(200); ran[i] = 1; }];
        }
        for (int i = CHAIN - 1; i > 0; i--) { const int j = (int)(rand_r(&seed) % (unsigned)(i + 1)), m = mixed[i]; mixed[i] = mixed[j]; mixed[j] = m; }
        next = mixes = 0;
        for (intptr_t i = 0; i < THREADS; i++) { pthread_create(&t[i], NULL, commits_told, NULL); pthread_create(&t[THREADS + i], NULL, waiter, (void *)i); }
        for (int i = 0; i < 2 * THREADS; i++) pthread_join(t[i], NULL);
        int ok = !mixes;
        for (int i = 0; i < CHAIN; i++) ok &= ran[i];
        for (int i = 0; i < WORDS; i++) ok &= v[i] == want;
        wrong += !ok;
    }
    verdict("waits", wrong, rounds);
}

static id<MTLSharedEvent> event;
static id<MTLBuffer> turns;
static id<MTLCommandQueue> sides[2];
static int enqueues;
static void *side(void *number) {
    const uint64_t s = (uint64_t)(intptr_t)number;
    for (uint32_t i = 0; i < CHAIN; i++) @autoreleasepool {
        id<MTLCommandBuffer> cb = [sides[s] commandBuffer];
        if (enqueues) [cb enqueue];
        [cb encodeWaitForEvent:event value:2 * i + s]; kernel(cb, chain, turns, nil, (uint32_t)(2 * i + s)); [cb encodeSignalEvent:event value:2 * i + s + 1];
        [cb commit];
        if (i == CHAIN - 1) mixes += !over(cb);
    }
    return NULL;
}
static void events(int enqueue) {
    int wrong = 0; enqueues = enqueue;
    for (int r = 0; r < rounds; r++) @autoreleasepool {
        event = [d newSharedEvent]; turns = words(); uint32_t *v = turns.contents, want = 1; pthread_t t[2]; mixes = 0;
        for (int i = 0; i < WORDS; i++) v[i] = 1;
        for (uint32_t i = 0; i < 2 * CHAIN; i++) want = want * 3 + i;
        for (intptr_t i = 0; i < 2; i++) pthread_create(&t[i], NULL, side, (void *)i);
        for (int i = 0; i < 2; i++) pthread_join(t[i], NULL);
        int ok = !mixes;
        for (int i = 0; i < WORDS; i++) ok &= v[i] == want;
        wrong += !ok; [event release];
        if (!ok && mixes) break; /* each hang takes seconds */
    }
    verdict(enqueue ? "events, enqueued" : "events", wrong, rounds);
}

static void other_queue(void) {
    int wrong = 0;
    for (int r = 0; r < rounds; r++) @autoreleasepool {
        dispatch_semaphore_t s = dispatch_semaphore_create(0);
        id<MTLCommandBuffer> x = [sides[0] commandBuffer], y = [sides[1] commandBuffer];
        draw(x, 500); draw(y, 500); [y enqueue]; [y commit];
        [x addCompletedHandler:^(id<MTLCommandBuffer> b) { id<MTLCommandBuffer> i = [sides[1] commandBuffer]; draw(i, 10); [i enqueue]; [i commit]; [i waitUntilCompleted]; dispatch_semaphore_signal(s); }];
        [x enqueue]; [x commit];
        const int hangs = dispatch_semaphore_wait(s, dispatch_time(DISPATCH_TIME_NOW, 5000000000)) != 0;
        wrong += hangs || !over(y);
        if (hangs) break;
        dispatch_release(s);
    }
    verdict("other queue", wrong, rounds);
}

static void dropped(void) {
    int wrong = 0;
    for (int r = 0; r < rounds; r++) {
        id<MTLBuffer> a = [d newBufferWithLength:WORDS * 4 options:0]; uint32_t *v = a.contents, want = 1; pthread_t t[THREADS]; int n = 0;
        id<MTLCommandBuffer> gone[CHAIN];
        for (int i = 0; i < WORDS; i++) v[i] = 1;
        @autoreleasepool {
            for (int i = 0; i < CHAIN + CHAIN / 2; i++) {
                id<MTLCommandBuffer> cb = [[q commandBuffer] retain]; kernel(cb, chain, a, nil, (uint32_t)i); [cb enqueue];
                if (i % 3 == 1) gone[n++] = cb;
                else { list[i - n] = cb; mixed[i - n] = i - n; want = want * 3 + (uint32_t)i; }
            }
        }
        next = 0;
        for (int i = 0; i < THREADS; i++) pthread_create(&t[i], NULL, commits, NULL);
        while (n) [gone[--n] release];
        for (int i = 0; i < THREADS; i++) pthread_join(t[i], NULL);
        int ok = 1;
        for (int i = 0; i < CHAIN; i++) { ok &= over(list[i]); [list[i] release]; }
        for (int i = 0; i < WORDS; i++) ok &= v[i] == want;
        wrong += !ok; [a release];
        if (!ok) break;
    }
    verdict("dropped", wrong, rounds);
}
static void thrown_away(void) {
    id<MTLBuffer> a = words(); uint32_t *v = a.contents; v[0] = 1; id<MTLCommandBuffer> y = nil;
    @autoreleasepool { id<MTLCommandBuffer> x = [q commandBuffer]; kernel(x, chain, a, nil, 1); [x enqueue]; y = [[q commandBuffer] retain]; kernel(y, chain, a, nil, 2); [y commit]; }
    const int ok = over(y) && v[0] == 5;
    verdict("thrown away", !ok, 1); [y release];
}
int main(int c, char **v) { @autoreleasepool {
    alarm(300); setvbuf(stdout, NULL, _IOLBF, 0);
    const int own = c > 1 && v[1][0] != '-';
    if (c > 2) rounds = atoi(v[2]);
    if (own) { NSBundle *b = [NSBundle bundleWithPath:@(v[1])]; if (![b load]) { puts("the plug-in does not load"); return 2; } d = [[[b principalClass] alloc] initWithAcceleratorPort:host_service()]; }
    else d = MTLCreateSystemDefaultDevice();
    if (!d) { puts("no device"); return 2; }
    printf("queue_order: %s, %d rounds\n", d.name.UTF8String, rounds);
    NSError *err = nil; id<MTLLibrary> l = [d newLibraryWithSource:src options:nil error:&err]; if (!l) { printf("no library: %s\n", err.localizedDescription.UTF8String); return 2; }
    id<MTLComputePipelineState> __strong *const p[3] = {&chain, &put, &take}; NSString *const names[3] = {@"chain", @"put", @"take"};
    for (int i = 0; i < 3; i++) if (!(*p[i] = [d newComputePipelineStateWithFunction:[l newFunctionWithName:names[i]] error:&err])) { puts("no pipeline"); return 2; }
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:SIDE height:SIDE mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; td.storageMode = MTLStorageModePrivate; picture = [d newTextureWithDescriptor:td];
    MTLRenderPipelineDescriptor *rd = [[MTLRenderPipelineDescriptor new] autorelease]; rd.vertexFunction = [l newFunctionWithName:@"corner"]; rd.fragmentFunction = [l newFunctionWithName:@"slow"];
    rd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; if (!(slow = [d newRenderPipelineStateWithDescriptor:rd error:&err])) { printf("no pipeline: %s\n", err.localizedDescription.UTF8String); return 2; }
    for (int i = 0; i < 2; i++) sides[i] = [d newCommandQueue];
    q = [d newCommandQueue]; scratch = [d newBufferWithLength:WORDS * 4 options:0];
    enqueued(); threads(); shared("scratch", 0); shared("pictures", 1); handlers();
    early(0); early(1); waits(); events(0); events(1); other_queue();
    if (own || c > 3) { dropped(); thrown_away(); }
    printf("queue_order: %s\n", bad ? "FAILED" : "PASSED"); return bad != 0; } }
