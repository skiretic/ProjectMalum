/* SPDX-License-Identifier: MIT */
/* scheduled: a program passes an IOSurface on as soon as its command buffer is scheduled. By then the surface's seed has moved, and who
 * locks the surface for the CPU gets the finished picture; who copies it with the GPU, on another queue, does too.
 *   plain     -commit, -waitUntilScheduled
 *   enqueued  the same with -enqueue: the work is recorded first
 *   handler   with a scheduled handler, as ANGLE's: it sees Scheduled, and has run when -waitUntilScheduled returns, however long it takes
 *   nested    the handler commits work of its own and waits for it
 *   scheduled PLUGIN.bundle|- [LOOPS]     "-": the system's own device
 * LOOPS makes the pixels expensive, so that the GPU still draws when the lock is asked for. The software GPU has no lock that waits:
 * there the pixels are looked at after -waitUntilCompleted. For the software GPU: link build/g77/host/libhostgpu.dylib. For the
 * device: -DDEVICE -framework IOKit. */
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#include <mach/mach.h>
#include <time.h>
#include <unistd.h>
#ifdef DEVICE
#include <IOKit/IOKitLib.h>
static mach_port_t host_service(void) { return IOServiceGetMatchingService(0, IOServiceMatching("IOAccelerator")); }
enum { SIDE = 1024, ROUNDS = 8, LOCKS = 1 };
#else
mach_port_t host_service(void);
enum { SIDE = 64, ROUNDS = 8, LOCKS = 0 };
#endif
@interface NSObject (Plugin)
- (id)initWithAcceleratorPort:(mach_port_t)port;
@end
static NSString *const src = @"#include <metal_stdlib>\nusing namespace metal;\n"
    "vertex float4 corner(uint i[[vertex_id]]){return float4(i==1?3:-1,i==2?3:-1,0,1);}\n"
    "fragment float4 slow(constant float &c[[buffer(0)]], constant int &n[[buffer(1)]]){float x=c;for(int k=0;k<n;k++)x=fract(x*1.7+0.1);return float4(c+x*1e-6,c,c,1);}\n";
static double ms(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e6; }
static int off(const uint8_t *p, size_t row, int want) { /* pixels that are not the wanted gray */
    int n = 0;
    for (int y = 0; y < SIDE; y++)
        for (int x = 0; x < SIDE; x++) n += abs(p[y * row + 4 * x + 1] - want) > 1;
    return n;
}
int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0), setenv("MALUM_G77_APP", "1", 0), alarm(100);
    int bad = 0;
    const int loops = argc > 2 ? atoi(argv[2]) : LOCKS ? 400 : 4;
    @autoreleasepool {
        const BOOL own = argc < 2 || !strcmp(argv[1], "-");
        NSBundle *p = own ? nil : [NSBundle bundleWithPath:@(argv[1])];
        id<MTLDevice> d = own ? MTLCreateSystemDefaultDevice() : [p load] ? [[p.principalClass alloc] initWithAcceleratorPort:host_service()] : nil;
        NSError *e = nil;
        id<MTLLibrary> l = [d newLibraryWithSource:src options:nil error:&e];
        if (!l) return printf("no device or library: %s\n", e.description.UTF8String), 2;
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [l newFunctionWithName:@"corner"], pd.fragmentFunction = [l newFunctionWithName:@"slow"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        id<MTLRenderPipelineState> slow = [d newRenderPipelineStateWithDescriptor:pd error:&e];
        if (!slow) return printf("no pipeline: %s\n", e.description.UTF8String), 2;
        id<MTLCommandQueue> q = [d newCommandQueue], other = [d newCommandQueue];
        IOSurfaceRef s = IOSurfaceCreate((CFDictionaryRef) @{(id)kIOSurfaceWidth: @(SIDE), (id)kIOSurfaceHeight: @(SIDE), (id)kIOSurfaceBytesPerElement: @4, (id)kIOSurfacePixelFormat: @((unsigned)'BGRA')});
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:SIDE height:SIDE mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> t = [d newTextureWithDescriptor:td iosurface:s plane:0];
        id<MTLBuffer> copy = [d newBufferWithLength:SIDE * SIDE * 4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> extra = [d newBufferWithLength:4096 options:MTLResourceStorageModeShared];
        { /* the surface's way to the GPU, which is made at the first use, may take a lock of its own */
            id<MTLCommandBuffer> b = [q commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = t, rp.colorAttachments[0].loadAction = MTLLoadActionClear, rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            [[b renderCommandEncoderWithDescriptor:rp] endEncoding], [b commit], [b waitUntilCompleted];
        }
        static const char *const names[] = {"plain", "enqueued", "handler", "nested"};
        for (int r = 0; r < 4 * ROUNDS; r++) @autoreleasepool {
            const int mode = r / ROUNDS, want = 20 + 7 * r;
            const float c = want / 255.f;
            __block int scheduled = 0, completed = 0, early = 0;
            id<MTLCommandBuffer> b = [q commandBuffer];
            if (mode == 1) [b enqueue];
            if (mode == 2) [b addScheduledHandler:^(id<MTLCommandBuffer> x) {
                early = x.status != MTLCommandBufferStatusScheduled;
                usleep(2000), scheduled++;
            }];
            if (mode == 3) [b addScheduledHandler:^(id<MTLCommandBuffer> x) {
                id<MTLCommandBuffer> in = [other commandBuffer];
                id<MTLBlitCommandEncoder> y = [in blitCommandEncoder];
                [y fillBuffer:extra range:NSMakeRange(0, 4096) value:(uint8_t)want], [y endEncoding];
                [in commit], [in waitUntilCompleted];
                early = ((uint8_t *)extra.contents)[4095] != want;
                scheduled++;
            }];
            [b addCompletedHandler:^(id<MTLCommandBuffer> x) { completed += x.status == MTLCommandBufferStatusCompleted; }];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = t, rp.colorAttachments[0].loadAction = MTLLoadActionClear, rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> x = [b renderCommandEncoderWithDescriptor:rp];
            [x setRenderPipelineState:slow], [x setFragmentBytes:&c length:4 atIndex:0], [x setFragmentBytes:&loops length:4 atIndex:1];
            [x drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3], [x endEncoding];
            const uint32_t seed = IOSurfaceGetSeed(s);
            const double t0 = ms();
            [b commit], [b waitUntilScheduled];
            const double t1 = ms();
            const int ran = scheduled;
            const uint32_t moved = IOSurfaceGetSeed(s) - seed;
            const int status = (int)b.status;
            id<MTLCommandBuffer> after = [other commandBuffer];
            if (r & 1) {
                id<MTLBlitCommandEncoder> y = [after blitCommandEncoder];
                [y copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(SIDE, SIDE, 1) toBuffer:copy destinationOffset:0 destinationBytesPerRow:SIDE * 4 destinationBytesPerImage:SIDE * SIDE * 4];
                [y endEncoding], [after commit];
            }
            if (!LOCKS && !own) [b waitUntilCompleted];
            const double t2 = ms();
            IOSurfaceLock(s, kIOSurfaceLockReadOnly, NULL);
            const double t3 = ms();
            const int wrong = off(IOSurfaceGetBaseAddress(s), IOSurfaceGetBytesPerRow(s), want);
            IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, NULL);
            [b waitUntilCompleted];
            const double t4 = ms();
            int copied = 0;
            if (r & 1) [after waitUntilCompleted], copied = off(copy.contents, SIDE * 4, want);
            const int fail = wrong || copied || moved != 1 || IOSurfaceGetSeed(s) - seed != 1 || status < MTLCommandBufferStatusScheduled || (mode >= 2 && (ran != 1 || scheduled != 1 || early)) || completed != 1;
            bad += fail;
            if (fail || r % ROUNDS == ROUNDS - 1)
                printf("%s %s: scheduled after %.2f ms (status %d, seed +%u), lock after %.2f ms, completed at %.2f ms, %d pixels wrong, %d in the copy, handlers %d %d\n", fail ? "FAIL" : "ok  ", names[mode], t1 - t0, status, moved, t3 - t2, t4 - t0, wrong, copied, scheduled, completed);
        }
    }
    printf("scheduled: %s\n", bad ? "FAILED" : "PASSED");
    return bad != 0;
}
