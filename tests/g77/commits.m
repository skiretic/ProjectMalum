/* SPDX-License-Identifier: MIT */
/* WindowServer's command buffers that complete on another thread: in the order of their commits, also those that are waited for,
 * those that are committed and waited for inside a completed handler, and with work of another thread between: commits PLUGIN.bundle */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <mach/mach.h>
#include <pthread.h>
#include <unistd.h>
mach_port_t host_service(void);
@interface NSObject (Plugin)
- (id)initWithAcceleratorPort:(mach_port_t)port;
@end
enum { N = 300 };
static _Atomic int g_done, g_wrong, g_inner, g_aside;
static id<MTLTexture> g_t[4];
static id<MTLCommandBuffer> clear(id<MTLCommandQueue> q, int n) {
    id<MTLCommandBuffer> b = [q commandBuffer];
    MTLRenderPassDescriptor *r = [MTLRenderPassDescriptor renderPassDescriptor];
    r.colorAttachments[0].texture = g_t[n & 3], r.colorAttachments[0].loadAction = MTLLoadActionClear, r.colorAttachments[0].storeAction = MTLStoreActionStore;
    r.colorAttachments[0].clearColor = MTLClearColorMake((n & 255) / 255., 0, 0, 1);
    [[b renderCommandEncoderWithDescriptor:r] endEncoding];
    return b;
}
int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0), setenv("MALUM_G77_APP", "1", 0), setprogname("WindowServer"), alarm(60);
    @autoreleasepool {
        NSBundle *p = [NSBundle bundleWithPath:@(argc > 1 ? argv[1] : "")];
        id<MTLDevice> d = [p load] ? [[p.principalClass alloc] initWithAcceleratorPort:host_service()] : nil;
        if (!d) return printf("no plug-in\n"), 2;
        id<MTLCommandQueue> q = [d newCommandQueue], other = [d newCommandQueue];
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:64 height:64 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, td.storageMode = MTLStorageModePrivate;
        for (int i = 0; i < 4; i++) g_t[i] = [d newTextureWithDescriptor:td];
        for (int n = 0; n < N; n++) @autoreleasepool {
            id<MTLCommandBuffer> b = clear(q, n);
            [b addCompletedHandler:^(id<MTLCommandBuffer> x) {
                if (g_done++ != n || x.status != MTLCommandBufferStatusCompleted) g_wrong++;
                g_aside += !pthread_main_np();
                if (n % 7 == 3) {
                    id<MTLCommandBuffer> i = clear(other, n);
                    [i addCompletedHandler:^(id<MTLCommandBuffer> y) { g_inner++; }];
                    [i commit], [i waitUntilCompleted];
                    if (i.status != MTLCommandBufferStatusCompleted) g_wrong++;
                }
            }];
            [b commit];
            if (n % 5 == 4) {
                [b waitUntilCompleted];
                if (b.status != MTLCommandBufferStatusCompleted || g_done != n + 1) g_wrong++;
            }
        }
        for (int i = 0; i < 5000 && g_done < N; i++) usleep(1000);
    }
    const int inner = (N + 3) / 7;
    printf("commits: %d of %d completed, %d of %d inside handlers, %d on another thread, %d wrong  %s\n", g_done, N, g_inner, inner, g_aside, g_wrong, g_done == N && g_inner == inner && !g_wrong ? "PASSED" : "FAILED");
    return 0;
}
