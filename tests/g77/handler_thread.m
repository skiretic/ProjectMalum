/* SPDX-License-Identifier: MIT */
/* handler_thread: the scheduled and the completed handler of a command buffer wait for something that the committing thread does only when
 * -commit has returned. Apple's driver runs both on threads of its own, so all is well there; a driver that runs them within -commit hangs.
 * For each kind of work: nothing, compute, a copy, a render pass. Then the same with a lock that the thread holds during -commit.
 *   handler_thread PLUGIN.bundle|-     "-": the system's own device
 * For the software GPU: link build/g77/host/libhostgpu.dylib. For the device: -DDEVICE -framework IOKit. */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <mach/mach.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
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
enum { NOTHING, COMPUTE, COPY, RENDER, WORKS };
static const char *const works[] = {"nothing", "compute", "copy", "render"}, *const waits[] = {"scheduled", "completed", "scheduled, lock", "completed, lock"};
static int hangs; /* the handler that never came back is still there, so the program ends at once then */
int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0), setenv("MALUM_G77_APP", "1", 0);
    @autoreleasepool {
        const BOOL own = argc < 2 || !strcmp(argv[1], "-");
        NSBundle *p = own ? nil : [NSBundle bundleWithPath:@(argv[1])];
        id<MTLDevice> d = own ? MTLCreateSystemDefaultDevice() : [p load] ? [[p.principalClass alloc] initWithAcceleratorPort:host_service()] : nil;
        NSError *e = nil;
        id<MTLLibrary> l = [d newLibraryWithSource:@"#include <metal_stdlib>\nusing namespace metal;\nkernel void one(device uint *b[[buffer(0)]], uint i[[thread_position_in_grid]]){b[i]+=1;}\n" options:nil error:&e];
        id<MTLComputePipelineState> f = l ? [d newComputePipelineStateWithFunction:[l newFunctionWithName:@"one"] error:&e] : nil;
        if (!f) return printf("no device or pipeline: %s\n", e.description.UTF8String), 2;
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:64 height:64 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget, td.storageMode = MTLStorageModePrivate;
        id<MTLTexture> t = [d newTextureWithDescriptor:td];
        id<MTLBuffer> buffer = [d newBufferWithLength:4096 options:MTLResourceStorageModeShared], copy = [d newBufferWithLength:4096 options:MTLResourceStorageModeShared];
        memset(buffer.contents, 0, 4096), memset(copy.contents, 0, 4096);
        id<MTLCommandQueue> q = [d newCommandQueue];
        const int only = getenv("ONLY") ? atoi(getenv("ONLY")) : -1; /* a single case, since a hang ends the program */
        unsigned count = 0;
        for (int k = 0; k < 4 * WORKS; k++) @autoreleasepool {
            if (only >= 0 && k != only) continue;
            const int work = k / 4, late = k & 1, locked = k & 2;
            dispatch_semaphore_t go = dispatch_semaphore_create(0), over = dispatch_semaphore_create(0);
            static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
            __block atomic_int done = 0;
            __block BOOL same = NO;
            const pthread_t me = pthread_self();
            id<MTLCommandBuffer> b = [q commandBuffer];
            if (work == COMPUTE) {
                id<MTLComputeCommandEncoder> x = [b computeCommandEncoder];
                [x setComputePipelineState:f], [x setBuffer:buffer offset:0 atIndex:0];
                [x dispatchThreads:MTLSizeMake(1024, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)], [x endEncoding], count++;
            } else if (work == COPY) {
                id<MTLBlitCommandEncoder> x = [b blitCommandEncoder];
                [x copyFromBuffer:buffer sourceOffset:0 toBuffer:copy destinationOffset:0 size:4096], [x endEncoding];
            } else if (work == RENDER) {
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                rp.colorAttachments[0].texture = t, rp.colorAttachments[0].loadAction = MTLLoadActionClear, rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                [[b renderCommandEncoderWithDescriptor:rp] endEncoding];
            }
            MTLCommandBufferHandler h = ^(id<MTLCommandBuffer> z) {
                same = pthread_equal(me, pthread_self()) != 0;
                if (same) { /* it would wait for itself */
                    dispatch_semaphore_signal(over);
                    return;
                }
                if (locked) pthread_mutex_lock(&lock), pthread_mutex_unlock(&lock);
                else dispatch_semaphore_wait(go, DISPATCH_TIME_FOREVER);
                done = z.status == (late ? MTLCommandBufferStatusCompleted : MTLCommandBufferStatusScheduled) || (!late && z.status == MTLCommandBufferStatusCompleted) ? 1 : -1;
                dispatch_semaphore_signal(over);
            };
            if (late) [b addCompletedHandler:h];
            else [b addScheduledHandler:h];
            if (locked) pthread_mutex_lock(&lock);
            [b commit];
            if (locked) pthread_mutex_unlock(&lock);
            else dispatch_semaphore_signal(go);
            const BOOL back = !dispatch_semaphore_wait(over, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC));
            if (back) [b waitUntilCompleted];
            const BOOL result = !back || ((const uint32_t *)buffer.contents)[7] == count;
            const BOOL ok = back && !same && done == 1 && result;
            hangs += !ok;
            printf("%s %s, %s%s%s%s\n", ok ? "ok  " : "FAIL", works[work], waits[k & 3], same ? ": ran within -commit, on the committing thread" : "", back ? "" : ": never came back", result ? "" : ": wrong result");
            if (!back) break;
        }
    }
    printf("handler_thread: %s\n", hangs ? "FAILED" : "PASSED");
    fflush(stdout), _exit(hangs != 0);
}
