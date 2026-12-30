/* SPDX-License-Identifier: MIT */
/* surface_lock: IOSurfaceLock and a GPU that still works, every pixel looked at, thousands of times. Each round has its own color.
 *   here      the GPU draws, -waitUntilScheduled, this program locks and looks
 *   there     the same, but another program looks
 *   avoid     the same with kIOSurfaceLockAvoidSync: refused, or the picture is there
 *   to GPU    the processor writes, unlocks, the GPU copies
 *   from there the same, but another program writes
 *   reader    the GPU still copies a surface, the processor locks it for writing and changes it: the copy has the old color
 *   plane     the GPU draws the second plane of a surface with two, the lock is for all of it
 *   freed     surface, texture and command buffer are let go while the GPU draws
 *   hang      only when asked for: a job that does not end. The lock has to return
 *   surface_lock PLUGIN.bundle|- [ROUNDS [LOOPS]] [hang]     "-": the system's own device
 * clang -fno-objc-arc -DDEVICE -framework IOKit -framework IOSurface -framework Metal -framework Foundation */
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#include <IOKit/IOKitLib.h>
#include <spawn.h>
#include <time.h>
#include <unistd.h>
@interface NSObject (Plugin)
- (id)initWithAcceleratorPort:(mach_port_t)port;
@end
enum { SIDE = 256 };
struct order { uint32_t surface, writes, color; };
static NSString *const src = @"#include <metal_stdlib>\nusing namespace metal;\n"
    "vertex float4 corner(uint i[[vertex_id]]){return float4(i==1?3:-1,i==2?3:-1,0,1);}\n"
    "fragment float4 slow(constant float4 &c[[buffer(0)]], constant int &n[[buffer(1)]]){float x=c.x;for(int k=0;k<n;k++)x=fract(x*1.7+0.1);return c+x*1e-7;}\n"
    "fragment float4 look(float4 p[[position]], texture2d<float,access::read> t[[texture(0)]], constant int &n[[buffer(1)]]){float x=.3;for(int k=0;k<n;k++)x=fract(x*1.7+0.1);return t.read(uint2(p.xy)+uint(x*1e-3));}\n";
static id<MTLDevice> d;
static id<MTLCommandQueue> q;
static id<MTLRenderPipelineState> slow, slow2, look;
static uint32_t passes; /* SURFACE_LOCK_PASSES=1: the reading locks do not wait on our kernel (MALUM_LOCK_NO_PIXELS): the test has to fail */
static int loops = 300, bad, rounds = 2000;
static double ms(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e6; }
static uint32_t color(int r) { return 0xff000000u | (r * 37 % 251) << 16 | (r * 91 % 241) << 8 | r * 13 % 239; } /* the next one differs in each part */
static int look_at(const uint8_t *p, size_t row, uint32_t want) {
    int n = 0;
    for (int y = 0; y < SIDE; y++)
        for (int x = 0; x < SIDE; x++) n += *(const uint32_t *)(p + y * row + 4 * x) != want;
    return n;
}
static int cpu(IOSurfaceRef s, int writes, uint32_t c) {
    int n = 0;
    if (IOSurfaceLock(s, writes ? 0 : kIOSurfaceLockReadOnly | passes, NULL)) return SIDE * SIDE;
    uint8_t *p = IOSurfaceGetBaseAddress(s);
    const size_t row = IOSurfaceGetBytesPerRow(s);
    if (!writes) n = look_at(p, row, c);
    else
        for (int y = 0; y < SIDE; y++)
            for (int x = 0; x < SIDE; x++) *(uint32_t *)(p + y * row + 4 * x) = c;
    IOSurfaceUnlock(s, writes ? 0 : kIOSurfaceLockReadOnly, NULL);
    return n;
}
static int other_program(void) {
    struct order o;
    IOSurfaceRef s = NULL;
    uint32_t has = 0;
    while (read(0, &o, sizeof o) == sizeof o) {
        if (o.surface != has) {
            if (s) CFRelease(s);
            s = IOSurfaceLookup(has = o.surface);
        }
        const int n = s ? cpu(s, o.writes, o.color) : -1;
        if (write(1, &n, sizeof n) != sizeof n) break;
    }
    return 0;
}
static int to_other[2], from_other[2];
static int ask(IOSurfaceRef s, int writes, uint32_t c) {
    const struct order o = {IOSurfaceGetID(s), writes, c};
    int n = -1;
    if (write(to_other[1], &o, sizeof o) != sizeof o || read(from_other[0], &n, sizeof n) != sizeof n) return -1;
    return n;
}
static IOSurfaceRef surface(void) {
    return IOSurfaceCreate((CFDictionaryRef) @{(id)kIOSurfaceWidth: @(SIDE), (id)kIOSurfaceHeight: @(SIDE), (id)kIOSurfaceBytesPerElement: @4, (id)kIOSurfacePixelFormat: @((unsigned)'BGRA'), @"IOSurfaceIsGlobal": @YES});
}
static id<MTLTexture> texture(IOSurfaceRef s, MTLPixelFormat f, int side, int plane) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f width:side height:side mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    return [d newTextureWithDescriptor:td iosurface:s plane:plane];
}
static id<MTLCommandBuffer> draw(id<MTLTexture> t, id<MTLRenderPipelineState> p, uint32_t c, id<MTLTexture> from, int n) {
    id<MTLCommandBuffer> b = [q commandBuffer];
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = t, rp.colorAttachments[0].loadAction = MTLLoadActionDontCare, rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> x = [b renderCommandEncoderWithDescriptor:rp];
    const float v[4] = {(c >> 16 & 255) / 255.f, (c >> 8 & 255) / 255.f, (c & 255) / 255.f, 1};
    [x setRenderPipelineState:p], [x setFragmentBytes:v length:16 atIndex:0], [x setFragmentBytes:&n length:4 atIndex:1];
    if (from) [x setFragmentTexture:from atIndex:0];
    [x drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3], [x endEncoding];
    [b commit], [b waitUntilScheduled];
    return b;
}
static void verdict(const char *what, int rounds_wrong, long pixels, int early, double t) {
    bad += rounds_wrong != 0;
    printf("%s %-10s %d rounds, %d wrong (%ld pixels), the GPU still worked in %d, %.2f ms a round\n", rounds_wrong ? "FAIL" : "ok  ", what, rounds, rounds_wrong, pixels, early, t / rounds);
}
int main(int argc, char **argv) {
    if (argc > 1 && !strcmp(argv[1], "other")) return other_program();
    setvbuf(stdout, NULL, _IOLBF, 0), setenv("MALUM_G77_APP", "1", 0);
    if (getenv("SURFACE_LOCK_PASSES")) passes = 1u << 30;
    if (argc > 2) rounds = atoi(argv[2]);
    if (argc > 3) loops = atoi(argv[3]);
    @autoreleasepool {
        const BOOL own = argc < 2 || !strcmp(argv[1], "-");
        NSBundle *p = own ? nil : [NSBundle bundleWithPath:@(argv[1])];
        d = own ? MTLCreateSystemDefaultDevice() : [p load] ? [[p.principalClass alloc] initWithAcceleratorPort:IOServiceGetMatchingService(0, IOServiceMatching("IOAccelerator"))] : nil;
        NSError *e = nil;
        id<MTLLibrary> l = [d newLibraryWithSource:src options:nil error:&e];
        if (!l) return printf("no device or library: %s\n", e.description.UTF8String), 2;
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [l newFunctionWithName:@"corner"], pd.fragmentFunction = [l newFunctionWithName:@"slow"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        slow = [d newRenderPipelineStateWithDescriptor:pd error:&e];
        pd.fragmentFunction = [l newFunctionWithName:@"look"], look = [d newRenderPipelineStateWithDescriptor:pd error:&e];
        pd.fragmentFunction = [l newFunctionWithName:@"slow"], pd.colorAttachments[0].pixelFormat = MTLPixelFormatRG8Unorm, slow2 = [d newRenderPipelineStateWithDescriptor:pd error:&e];
        if (!slow || !look || !slow2) return printf("no pipeline: %s\n", e.description.UTF8String), 2;
        q = [d newCommandQueue];
        IOSurfaceRef s = surface(), o = surface();
        id<MTLTexture> t = texture(s, MTLPixelFormatBGRA8Unorm, SIDE, 0), u = texture(o, MTLPixelFormatBGRA8Unorm, SIDE, 0);
        if (argc > 4 && !strcmp(argv[4], "hang")) {
            id<MTLCommandBuffer> b = draw(t, slow, color(1), nil, 2000000000);
            const double a = ms();
            const kern_return_t k = IOSurfaceLock(s, kIOSurfaceLockReadOnly, NULL);
            const double z = ms() - a;
            if (!k) IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, NULL);
            [b waitUntilCompleted];
            printf("%s hang: the lock returned %#x after %.0f ms, command buffer status %d\n", z < 9000 ? "ok  " : "FAIL", k, z, (int)b.status);
            return z >= 9000;
        }
        pipe(to_other), pipe(from_other);
        posix_spawn_file_actions_t a;
        posix_spawn_file_actions_init(&a);
        posix_spawn_file_actions_adddup2(&a, to_other[0], 0), posix_spawn_file_actions_adddup2(&a, from_other[1], 1);
        posix_spawn_file_actions_addclose(&a, to_other[1]), posix_spawn_file_actions_addclose(&a, from_other[0]);
        extern char **environ;
        pid_t child = 0;
        if (posix_spawn(&child, argv[0], &a, NULL, (char *[]){argv[0], "other", NULL}, environ)) return printf("no other program\n"), 2;
        close(to_other[0]), close(from_other[1]);
        static const char *const names[] = {"here", "there", "avoid", "to GPU", "from there", "reader", "plane", "freed"};
        IOSurfaceRef two = IOSurfaceCreate((CFDictionaryRef) @{(id)kIOSurfaceWidth: @(2 * SIDE), (id)kIOSurfaceHeight: @(2 * SIDE), (id)kIOSurfacePixelFormat: @((unsigned)'420v'), (id)kIOSurfacePlaneInfo: @[
            @{(id)kIOSurfacePlaneWidth: @(2 * SIDE), (id)kIOSurfacePlaneHeight: @(2 * SIDE), (id)kIOSurfacePlaneBytesPerElement: @1},
            @{(id)kIOSurfacePlaneWidth: @(SIDE), (id)kIOSurfacePlaneHeight: @(SIDE), (id)kIOSurfacePlaneBytesPerElement: @2}]});
        id<MTLTexture> chroma = texture(two, MTLPixelFormatRG8Unorm, SIDE, 1);
        for (int m = 0; m < 8; m++) {
            int wrong = 0, early = 0;
            long pixels = 0;
            const double start = ms();
            for (int r = 1; r <= rounds; r++) @autoreleasepool {
                const uint32_t c = color(r + m), before = color(r + m + 7);
                id<MTLCommandBuffer> b = nil;
                int n = 0;
                if (m <= 2) b = draw(t, slow, c, nil, loops);
                early += b && b.status < MTLCommandBufferStatusCompleted;
                if (m == 0) n = cpu(s, 0, c);
                if (m == 1) n = ask(s, 0, c);
                if (m == 2) {
                    const uint32_t options = kIOSurfaceLockReadOnly | kIOSurfaceLockAvoidSync;
                    if (!IOSurfaceLock(s, options, NULL)) n = look_at(IOSurfaceGetBaseAddress(s), IOSurfaceGetBytesPerRow(s), c), IOSurfaceUnlock(s, options, NULL);
                }
                if (m == 3 || m == 4) {
                    n = m == 3 ? cpu(s, 1, c) : ask(s, 1, c);
                    b = draw(u, look, 0, t, 4), early += b.status < MTLCommandBufferStatusCompleted;
                    n += cpu(o, 0, c);
                }
                if (m == 5) {
                    n = cpu(s, 1, c);
                    b = draw(u, look, 0, t, loops), early += b.status < MTLCommandBufferStatusCompleted;
                    n += cpu(s, 1, before), n += cpu(o, 0, c);
                }
                if (m == 6) {
                    b = draw(chroma, slow2, c, nil, loops), early += b.status < MTLCommandBufferStatusCompleted;
                    IOSurfaceLock(two, kIOSurfaceLockReadOnly, NULL);
                    const uint8_t *at = IOSurfaceGetBaseAddressOfPlane(two, 1);
                    const size_t row = IOSurfaceGetBytesPerRowOfPlane(two, 1);
                    for (int y = 0; y < SIDE; y++)
                        for (int x = 0; x < SIDE; x++) n += at[y * row + 2 * x] != (c >> 16 & 255) || at[y * row + 2 * x + 1] != (c >> 8 & 255);
                    IOSurfaceUnlock(two, kIOSurfaceLockReadOnly, NULL);
                }
                if (m == 7) {
                    IOSurfaceRef x = surface();
                    id<MTLTexture> y = texture(x, MTLPixelFormatBGRA8Unorm, SIDE, 0);
                    b = draw(y, slow, c, nil, loops), early += b.status < MTLCommandBufferStatusCompleted;
                    [y release];
                    if (r & 1) n = cpu(x, 0, c);
                    CFRelease(x);
                }
                if (r == rounds) [b waitUntilCompleted];
                wrong += n != 0, pixels += n;
            }
            verdict(names[m], wrong, pixels, early, ms() - start);
        }
        close(to_other[1]);
    }
    printf("surface_lock: %s\n", bad ? "FAILED" : "PASSED");
    return bad != 0;
}
