/* SPDX-License-Identifier: MIT */
/* handler_order: a scheduled handler commits work of its own while older command buffers of the program still run. In which order do they
 * complete? F is long; N has a scheduled handler, which commits I; L is committed right behind N, on their queue.
 *   same       I on their queue too: Apple's driver completes them as F N I L, always (it hangs when the handler waits for I)
 *   other      I on another queue: anywhere behind F and N or between, but the other queue keeps its own order, so I comes behind O, which is
 *              long and was committed there before I, in every second round only after N
 *   waits      as other, and the handler waits for I
 *   signal     as other, and the handler waits for a semaphore that I's completed handler signals
 *   handler_order PLUGIN.bundle|- [LOOPS]     "-": the system's own device
 * For the software GPU: link build/g77/host/libhostgpu.dylib. For the device: -DDEVICE -framework IOKit. */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <mach/mach.h>
#include <stdatomic.h>
#include <time.h>
#include <unistd.h>
#ifdef DEVICE
#include <IOKit/IOKitLib.h>
enum { SIDE = 512 };
static mach_port_t host_service(void) { return IOServiceGetMatchingService(0, IOServiceMatching("IOAccelerator")); }
#else
enum { SIDE = 64 };
mach_port_t host_service(void);
#endif
@interface NSObject (Plugin)
- (id)initWithAcceleratorPort:(mach_port_t)port;
@end
enum { FIRST, NEXT, INNER, LAST, OLDER, KINDS, ROUNDS = 6 };
static const char *const names[] = {"same", "other", "waits", "signal"}, kinds[] = "FNILO";
int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0), setenv("MALUM_G77_APP", "1", 0), alarm(60);
    int bad = 0;
    const unsigned loops = argc > 2 ? atoi(argv[2]) : 2000;
    @autoreleasepool {
        const BOOL own = argc < 2 || !strcmp(argv[1], "-");
        NSBundle *p = own ? nil : [NSBundle bundleWithPath:@(argv[1])];
        id<MTLDevice> d = own ? MTLCreateSystemDefaultDevice() : [p load] ? [[p.principalClass alloc] initWithAcceleratorPort:host_service()] : nil;
        NSError *e = nil;
        id<MTLLibrary> l = [d newLibraryWithSource:@"#include <metal_stdlib>\nusing namespace metal;\nvertex float4 corner(uint i[[vertex_id]]){return float4(i==1?3:-1,i==2?3:-1,0,1);}\n"
            "fragment float4 slow(constant uint &n[[buffer(0)]], float4 p[[position]]){float x=p.x*0.01;for(uint k=0;k<n;k++)x=fract(x*1.7+0.1);return float4(x,0,0,1);}\n" options:nil error:&e];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [l newFunctionWithName:@"corner"], pd.fragmentFunction = [l newFunctionWithName:@"slow"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        id<MTLRenderPipelineState> f = l ? [d newRenderPipelineStateWithDescriptor:pd error:&e] : nil;
        if (!f) return printf("no device or pipeline: %s\n", e.description.UTF8String), 2;
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:SIDE height:SIDE mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget, td.storageMode = MTLStorageModePrivate;
        id<MTLTexture> t = [d newTextureWithDescriptor:td];
        id<MTLCommandQueue> q = [d newCommandQueue], other = [d newCommandQueue];
        for (int r = 0; r < 4 * ROUNDS; r++) @autoreleasepool {
            const int mode = r / ROUNDS;
            __block atomic_int n = 0;
            __block int first = 0, next = 0, inn = 0, last = 0, older = 0, waited = 0;
            dispatch_semaphore_t done = dispatch_semaphore_create(0);
            void (^fill)(id<MTLCommandBuffer>, int) = ^(id<MTLCommandBuffer> b, int kind) {
                const unsigned work = kind == FIRST || kind == OLDER ? loops : 1;
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                rp.colorAttachments[0].texture = t, rp.colorAttachments[0].loadAction = MTLLoadActionClear, rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLRenderCommandEncoder> x = [b renderCommandEncoderWithDescriptor:rp];
                [x setRenderPipelineState:f], [x setFragmentBytes:&work length:4 atIndex:0];
                [x drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3], [x endEncoding];
                [b addCompletedHandler:^(id<MTLCommandBuffer> z) {
                    const int k = ++n;
                    if (kind == FIRST) first = k; else if (kind == NEXT) next = k; else if (kind == INNER) inn = k; else if (kind == LAST) last = k; else older = k;
                    if (kind == INNER) dispatch_semaphore_signal(done);
                }];
            };
            dispatch_semaphore_t go = dispatch_semaphore_create(0), sent = dispatch_semaphore_create(0);
            NSMutableArray *inner = [NSMutableArray array]; /* holds I, with and without ARC */
            id<MTLCommandBuffer> a = [q commandBuffer], b = [q commandBuffer], c = [q commandBuffer], o = mode ? [other commandBuffer] : nil;
            fill(a, FIRST), fill(b, NEXT), fill(c, LAST);
            if (o) fill(o, OLDER);
            [b addScheduledHandler:^(id<MTLCommandBuffer> z) {
                dispatch_semaphore_wait(go, DISPATCH_TIME_FOREVER);
                id<MTLCommandBuffer> in = [mode ? other : q commandBuffer];
                fill(in, INNER), [in commit], [inner addObject:in];
                if (mode == 2) [in waitUntilCompleted];
                if (mode == 3) dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
                waited = in.status == MTLCommandBufferStatusCompleted;
                dispatch_semaphore_signal(sent);
            }];
            [a commit];
            if (r & 1) [o commit], [b commit];
            else [b commit], usleep(500), [o commit];
            dispatch_semaphore_signal(go);
            if (dispatch_semaphore_wait(sent, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC))) return printf("FAIL %s: the handler never came back\n", names[mode]), 1;
            [c commit], [c waitUntilCompleted], [o waitUntilCompleted], [b waitUntilCompleted], [inner[0] waitUntilCompleted];
            const BOOL order = first < next && next < last && (mode ? older < inn : next < inn && inn < last);
            const BOOL fail = !order || (mode >= 2 && !waited) || n != (mode ? KINDS : KINDS - 1);
            bad += fail;
            char s[KINDS + 1] = "-----";
            const int place[KINDS] = {first, next, inn, last, older};
            for (int k = 0; k < KINDS; k++) if (place[k]) s[place[k] - 1] = kinds[k];
            printf("%s %s: %s\n", fail ? "FAIL" : "ok  ", names[mode], s);
        }
    }
    printf("handler_order: %s\n", bad ? "FAILED" : "PASSED");
    return bad != 0;
}
