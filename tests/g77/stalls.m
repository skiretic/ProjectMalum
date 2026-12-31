/* SPDX-License-Identifier: MIT */
/* stalls: what a program draws again and again must not cost new memory again and again. As in SuperTuxKart with high graphics: several passes
 * a picture, and now and then, when much comes into view, a few pictures whose last pass fills several tiler heaps of 64 MB.
 *   stalls PLUGIN.bundle [TIMES]
 * With HOST_MEMORY=MiB and HOST_ALLOCATE=US on the software GPU (iokit_host.cpp), and MALUM_STALLS=MS, which writes what took long. */
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#include <mach/mach_time.h>
#ifdef DEVICE
#include <IOKit/IOKitLib.h>
static mach_port_t host_service(void) { return IOServiceGetMatchingService(0, IOServiceMatching("IOAccelerator")); }
static void host_made(unsigned long out[3]) { out[0] = out[1] = out[2] = 0; }
#else
mach_port_t host_service(void);
void host_made(unsigned long out[3]);
#endif
@interface NSObject (Plugin)
- (id)initWithAcceleratorPort:(mach_port_t)port;
@end
enum { SIDE = 128, CORNERS = 180, INDICES = 606, INSTANCES = 24, DRAWS = 45, PASSES = 7, AT_ONCE = 3, HEAVY = 3, LIGHT = 130 };
static NSString *const src = @"#include <metal_stdlib>\nusing namespace metal;\n"
    "struct V{float4 at[[position]];float4 a,b,c,d,e,f,g;};\n"
    "vertex V v(uint i[[vertex_id]],uint n[[instance_id]],constant float2*p[[buffer(0)]]){V o;float4 c=float4(float(n%7)/6,float(n%11)/10,float(n%13)/12,1);\n"
    " o.at=float4(p[i]*.05+float2(float(n%23)/11.5-1,float(n/23)/11-1),.5,1);o.a=c;o.b=c*.5;o.c=c*.25;o.d=c.yzxw;o.e=c.zxyw;o.f=1-c;o.g=c*c;return o;}\n"
    "fragment float4 f(V v[[stage_in]]){return float4((v.a+v.b+v.c+v.d+v.e+v.f*.1+v.g).xyz*.25,1);}\n";
static double now(void) {
    static mach_timebase_info_data_t t;
    if (!t.denom) mach_timebase_info(&t);
    return mach_absolute_time() * (double)t.numer / t.denom / 1e6;
}
int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0), setenv("MALUM_G77_APP", "1", 0);
    if (argc < 2) return puts("stalls PLUGIN.bundle [TIMES]"), 2;
    const int times = argc > 2 ? atoi(argv[2]) : 3, pictures = times * (LIGHT + HEAVY);
    int bad = 0;
    @autoreleasepool {
        NSBundle *b = [NSBundle bundleWithPath:@(argv[1])];
        id<MTLDevice> d = [b load] ? [[b.principalClass alloc] initWithAcceleratorPort:host_service()] : nil;
        if (!d) return puts("no plug-in"), 2;
        NSError *e = nil;
        id<MTLLibrary> lib = [d newLibraryWithSource:src options:nil error:&e];
        if (!lib) return printf("no library: %s\n", e.description.UTF8String), 2;
        id<MTLCommandQueue> q = [d newCommandQueue];
        MTLRenderPipelineDescriptor *p = [MTLRenderPipelineDescriptor new];
        p.vertexFunction = [lib newFunctionWithName:@"v"], p.fragmentFunction = [lib newFunctionWithName:@"f"];
        p.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        id<MTLRenderPipelineState> state = [d newRenderPipelineStateWithDescriptor:p error:&e];
        if (!state) return printf("no pipeline: %s\n", e.description.UTF8String), 2;
        id<MTLBuffer> corners = [d newBufferWithLength:CORNERS * 8 options:0], indices = [d newBufferWithLength:INDICES * 2 options:0];
        for (int i = 0; i < CORNERS * 2; i++) ((float *)corners.contents)[i] = (float)(i * 7919 % 1000) / 500 - 1;
        for (int i = 0; i < INDICES; i++) ((uint16_t *)indices.contents)[i] = (uint16_t)(i * 31 % CORNERS);
        MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:SIDE height:SIDE mipmapped:NO];
        t.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, t.storageMode = MTLStorageModeShared;
        id<MTLTexture> shown[AT_ONCE], other[PASSES];
        for (int i = 0; i < AT_ONCE; i++) {
            IOSurfaceRef s = IOSurfaceCreate((__bridge CFDictionaryRef)@{@"IOSurfaceWidth" : @(SIDE), @"IOSurfaceHeight" : @(SIDE), @"IOSurfaceBytesPerElement" : @4, @"IOSurfacePixelFormat" : @('BGRA')});
            shown[i] = [d newTextureWithDescriptor:t iosurface:s plane:0];
            if (!shown[i]) return puts("no surface"), 2;
        }
        for (int i = 0; i < PASSES; i++) other[i] = [d newTextureWithDescriptor:t];
        dispatch_semaphore_t room = dispatch_semaphore_create(AT_ONCE);
        __block _Atomic int failed = 0;
        unsigned long before[3], after[3], known = 0, large = 0;
        double longest = 0;
        NSMutableData *first = nil;
        for (int i = 0; i < pictures; i++) @autoreleasepool {
            const double t0 = now();
            const bool heavy = i % (LIGHT + HEAVY) >= LIGHT, again = i >= LIGHT + HEAVY;
            host_made(before);
            dispatch_semaphore_wait(room, DISPATCH_TIME_FOREVER);
            id<MTLCommandBuffer> cb = [q commandBuffer];
            for (int n = 0; n < PASSES; n++) {
                MTLRenderPassDescriptor *r = [MTLRenderPassDescriptor renderPassDescriptor];
                r.colorAttachments[0].texture = n == PASSES - 1 ? shown[i % AT_ONCE] : other[n];
                r.colorAttachments[0].loadAction = MTLLoadActionClear, r.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLRenderCommandEncoder> c = [cb renderCommandEncoderWithDescriptor:r];
                [c setRenderPipelineState:state], [c setVertexBuffer:corners offset:0 atIndex:0];
                const bool full = heavy && n == PASSES - 1;
                for (int k = 0; k < (full ? DRAWS : 1); k++)
                    [c drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:INDICES indexType:MTLIndexTypeUInt16 indexBuffer:indices indexBufferOffset:0 instanceCount:full ? INSTANCES : 2 baseVertex:0 baseInstance:full ? k * 11 : 0];
                [c endEncoding];
            }
            [cb addCompletedHandler:^(id<MTLCommandBuffer> done) { if (done.status != MTLCommandBufferStatusCompleted) failed++; dispatch_semaphore_signal(room); }];
            [cb commit];
            if (i % (LIGHT + HEAVY) == LIGHT + HEAVY - 1) {
                [cb waitUntilCompleted];
                NSMutableData *m = [NSMutableData dataWithLength:SIDE * SIDE * 4];
                [shown[i % AT_ONCE] getBytes:m.mutableBytes bytesPerRow:SIDE * 4 fromRegion:MTLRegionMake2D(0, 0, SIDE, SIDE) mipmapLevel:0];
                if (first && ![first isEqual:m]) bad++, puts("the last picture is DIFFERENT from that of the first time");
                first = [m retain];
            }
            host_made(after);
            const unsigned long bytes = after[0] - before[0];
            const double ms = now() - t0;
            if (again) known += bytes, large += after[1] - before[1];
            if (again && ms > longest) longest = ms;
            if (bytes >> 20 || ms > 100) printf("picture %3d: %4.0f ms, %4lu MB of new memory in %lu large buffers, %lu MB in all\n", i, ms, bytes >> 20, after[1] - before[1], after[2] >> 20);
        }
        for (int i = 0; i < AT_ONCE; i++) dispatch_semaphore_wait(room, DISPATCH_TIME_FOREVER);
        if (large || known >> 20 > 48) bad++; /* the first time brought what the others need. A pool that is new may still get its small one */
        if (failed) bad++;
        printf("stalls: %s, after the first time %lu MB of new memory in %lu large buffers, longest picture %.0f ms, %d failed\n", bad ? "FAILED" : "PASSED", known >> 20, large, longest, (int)failed);
    }
    return bad != 0;
}
