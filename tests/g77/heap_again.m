/* SPDX-License-Identifier: MIT */
/* heap_again: large draws that come again in every picture, as games have them. What the plug-in finds out about their indices (rp_count_heap)
 * must not be found out again each time: after the first pictures there is one wait for the GPU in a picture, the program's own, and no more
 * jobs than where the camera stands still. And what it knows must not outlive the indices.
 *   heap_again PLUGIN.bundle [SCENE ...]
 * Every last picture is compared with the same one drawn in small parts from indices that the CPU can read. On a device only that is checked,
 * and the time of a picture is printed. */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <mach/mach_time.h>
#ifdef DEVICE
#include <IOKit/IOKitLib.h>
static mach_port_t host_service(void) { return IOServiceGetMatchingService(0, IOServiceMatching("IOAccelerator")); }
static unsigned long host_jobs(void) { return 0; }
static unsigned long host_waits(void) { return 0; }
#else
mach_port_t host_service(void);
unsigned long host_jobs(void), host_waits(void);
#endif
@interface NSObject (Plugin)
- (id)initWithAcceleratorPort:(mach_port_t)port;
@end
enum { SIDE = 128, CORNERS = 180, INDICES = 606, MESHES = 12, MANY = 300, FLIGHT = 3, RANDOM = 250000, FIRST = 4, PICTURES = 12 };
static NSString *const src = @"#include <metal_stdlib>\nusing namespace metal;\n"
    "struct V{float4 at[[position]];float4 a,b,c,d,e,f,g;};struct P{float4 at[[position]];float4 c;float size[[point_size]];};\n"
    "static float r(uint n){n=(n^61u)^(n>>16);n*=9u;n^=n>>4;n*=0x27d4eb2du;n^=n>>15;return float(n&0xffffu)/65536.;}\n"
    "vertex V v(uint i[[vertex_id]],uint n[[instance_id]],constant float2*p[[buffer(0)]],constant uint&m[[buffer(1)]]){V o;n+=m*31;float4 c=float4(r(n),r(n+7),r(n+99),1);\n"
    " o.at=float4(p[i]*.05+float2(r(n*3)*2-1,r(n*3+1)*2-1),r(n+5),1);o.a=c;o.b=c*.5;o.c=c*.25;o.d=c.yzxw;o.e=c.zxyw;o.f=1-c;o.g=c*c;return o;}\n"
    "fragment float4 f(V v[[stage_in]]){return float4((v.a+v.b+v.c+v.d+v.e+v.f*.1+v.g).xyz*.25,.5);}\n"
    "vertex P points(uint i[[vertex_id]]){P o;o.at=float4(r(i*2)*2-1,r(i*2+1)*2-1,.5,1);o.c=float4(r(i+5),r(i+9),r(i/3),.5);o.size=1;return o;}\n"
    "fragment float4 fp(P v[[stage_in]]){return v.c;}\n";
static id<MTLDevice> d;
static id<MTLCommandQueue> q;
static id<MTLLibrary> lib;
static id<MTLRenderPipelineState> mesh, points;
static id<MTLBuffer> corners, cpu_pool, pool, turns[FLIGHT], open_turns[FLIGHT], good, bad_order, place;
static id<MTLRenderPipelineState> pipeline(NSString *v, NSString *f) {
    MTLRenderPipelineDescriptor *p = [[MTLRenderPipelineDescriptor new] autorelease];
    p.vertexFunction = [[lib newFunctionWithName:v] autorelease], p.fragmentFunction = [[lib newFunctionWithName:f] autorelease];
    MTLRenderPipelineColorAttachmentDescriptor *c = p.colorAttachments[0];
    c.pixelFormat = MTLPixelFormatRGBA8Unorm, c.blendingEnabled = YES;
    c.sourceRGBBlendFactor = c.sourceAlphaBlendFactor = MTLBlendFactorSourceAlpha, c.destinationRGBBlendFactor = c.destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    NSError *e = nil;
    id<MTLRenderPipelineState> s = [d newRenderPipelineStateWithDescriptor:p error:&e];
    if (!s) printf("no pipeline %s: %s\n", v.UTF8String, e.description.UTF8String), exit(2);
    return s;
}
static id<MTLBuffer> buffer(size_t n, bool hidden) { return [d newBufferWithLength:n options:hidden ? MTLResourceStorageModePrivate : MTLResourceStorageModeShared]; }
static void copy(id<MTLCommandBuffer> cb, id<MTLBuffer> from, size_t at, id<MTLBuffer> to, size_t dst, size_t n) {
    id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
    [b copyFromBuffer:from sourceOffset:at toBuffer:to destinationOffset:dst size:n], [b endEncoding];
}
enum { SLOT = 1216, POOL = MANY * SLOT, STREAM = 256 }; /* bytes; one group of the copy's kernel, so one job; behind the meshes the game puts new things in every picture */
static void prepare(void) {
    corners = buffer(CORNERS * 8, false), cpu_pool = buffer(POOL + STREAM, false), pool = buffer(POOL + STREAM, true);
    for (int i = 0; i < CORNERS; i++) ((float *)corners.contents)[i * 2] = sinf(i * 2.4f) * (i % 7 + 1) / 7, ((float *)corners.contents)[i * 2 + 1] = cosf(i * 2.4f) * (i % 5 + 1) / 5;
    for (int m = 0; m < MANY; m++)
        for (int i = 0; i < INDICES; i++) *(uint16_t *)((uint8_t *)cpu_pool.contents + m * SLOT + i * 2) = (uint16_t)((i / 3 + i % 3 + m) % CORNERS);
    good = buffer(RANDOM * 2, false), bad_order = buffer(RANDOM * 2, false), place = buffer(RANDOM * 2, true);
    uint32_t seed = 1;
    for (int i = 0; i < RANDOM; i++) {
        ((uint16_t *)good.contents)[i] = (uint16_t)(i / 4);
        seed = seed * 1664525u + 1013904223u, ((uint16_t *)bad_order.contents)[i] = (uint16_t)(seed >> 12);
    }
    id<MTLCommandBuffer> cb = [q commandBuffer];
    copy(cb, cpu_pool, 0, pool, 0, POOL);
    for (int i = 0; i < FLIGHT; i++) turns[i] = buffer(POOL, true), open_turns[i] = buffer(POOL, false), copy(cb, cpu_pool, 0, turns[i], 0, POOL);
    [cb commit], [cb waitUntilCompleted];
    mesh = pipeline(@"v", @"f"), points = pipeline(@"points", @"fp");
}
static const char *const scenes[] = {"still", "moving", "rotating", "shared", "streaming", "many", "reordered", "fresh"};
enum { STILL, MOVING, ROTATING, SHARED, STREAMING, CROWD, REORDERED, FRESH, SCENES };
static id<MTLTexture> target(void) {
    MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:SIDE height:SIDE mipmapped:NO];
    t.usage = MTLTextureUsageRenderTarget, t.storageMode = MTLStorageModeShared;
    return [d newTextureWithDescriptor:t];
}
/* picture 'n' of scene 's'; 'plain': in small parts, from memory that the CPU reads. False: it failed */
static bool picture(int s, int n, bool plain, id<MTLTexture> to) {
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLBuffer> from = plain ? cpu_pool : pool;
    const bool bad = s == REORDERED ? n >= PICTURES / 2 : n & 1; /* the order that this picture has */
    if (!plain && s == ROTATING) from = turns[n % FLIGHT];
    if (!plain && s == SHARED) from = open_turns[n % FLIGHT], memcpy(from.contents, cpu_pool.contents, POOL);
    if (!plain && s == STREAMING) copy(cb, cpu_pool, 0, pool, POOL, STREAM);
    if (s == REORDERED) {
        if (!plain && (!n || n == PICTURES / 2)) copy(cb, bad ? bad_order : good, 0, place, 0, RANDOM * 2);
        from = place;
    }
    if (!plain && s == FRESH) from = [buffer(RANDOM * 2, true) autorelease], copy(cb, bad ? bad_order : good, 0, from, 0, RANDOM * 2);
    if (plain && s >= REORDERED) from = bad ? bad_order : good;
    MTLRenderPassDescriptor *p = [MTLRenderPassDescriptor renderPassDescriptor];
    p.colorAttachments[0].texture = to, p.colorAttachments[0].loadAction = MTLLoadActionClear, p.colorAttachments[0].storeAction = MTLStoreActionStore, p.colorAttachments[0].clearColor = MTLClearColorMake(.1, .2, .3, 1);
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:p];
    if (s >= REORDERED) {
        [e setRenderPipelineState:points];
        const int part = plain ? 50000 : RANDOM;
        for (int at = 0; at < RANDOM; at += part) {
            if (at) { /* a job for each: together they need more than they count */
                [e endEncoding], p.colorAttachments[0].loadAction = MTLLoadActionLoad;
                e = [cb renderCommandEncoderWithDescriptor:p], [e setRenderPipelineState:points];
            }
            [e drawIndexedPrimitives:MTLPrimitiveTypePoint indexCount:part indexType:MTLIndexTypeUInt16 indexBuffer:from indexBufferOffset:at * 2];
        }
    } else {
        [e setRenderPipelineState:mesh], [e setVertexBuffer:corners offset:0 atIndex:0];
        for (uint32_t m = 0; m < (s == CROWD ? MANY : MESHES); m++) {
            const int in_view = s == STILL || s == CROWD ? 13 : 13 + (n * 7 + m * 5) % 11, part = plain ? 2 : in_view; /* all count over 1 MB */
            for (int at = 0; at < in_view; at += part)
                [e setVertexBytes:&m length:4 atIndex:1], [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:INDICES indexType:MTLIndexTypeUInt16 indexBuffer:from indexBufferOffset:m * SLOT instanceCount:MIN(part, in_view - at) baseVertex:0 baseInstance:at];
        }
    }
    [e endEncoding], [cb commit], [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) printf("%s, picture %d: %s\n", scenes[s], n, cb.error.localizedDescription.UTF8String);
    return cb.status == MTLCommandBufferStatusCompleted;
}
static double now(void) {
    static mach_timebase_info_data_t t;
    if (!t.denom) mach_timebase_info(&t);
    return mach_absolute_time() * (double)t.numer / t.denom / 1e6;
}
int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0), setenv("MALUM_G77_APP", "1", 0), setenv("G77_LATE", "1", 0); /* a job has not ended before somebody waits */
    if (argc < 2) return puts("heap_again PLUGIN.bundle [SCENE ...]"), 2;
    int bad = 0;
    @autoreleasepool {
        NSBundle *b = [NSBundle bundleWithPath:@(argv[1])];
        d = [b load] ? [[b.principalClass alloc] initWithAcceleratorPort:host_service()] : nil;
        if (!d) return puts("no plug-in"), 2;
        NSError *e = nil;
        lib = [d newLibraryWithSource:src options:nil error:&e], q = [d newCommandQueue];
        if (!lib) return printf("no library: %s\n", e.description.UTF8String), 2;
        prepare();
        id<MTLTexture> to = target(), other = target();
        static uint32_t got[SIDE * SIDE], want[SIDE * SIDE];
        for (int s = 0; s < SCENES; s++) {
            int wanted = argc < 3;
            for (int i = 2; i < argc; i++) wanted |= !strcmp(argv[i], scenes[s]);
            if (!wanted) continue;
            unsigned long jobs = 0, waits = 0, first_jobs = 0, first_waits = 0;
            unsigned wrong = 0, failed = 0;
            const int pictures = s == CROWD ? FIRST + 2 : PICTURES, checks = s == FRESH ? 2 : 1;
            double ms = 0;
            for (int n = 0; n < pictures; n++) @autoreleasepool {
                const unsigned long j = host_jobs(), w = host_waits();
                const double t = now();
                failed += !picture(s, n, false, to);
                if (n < FIRST) first_jobs += host_jobs() - j, first_waits += host_waits() - w;
                else jobs += host_jobs() - j, waits += host_waits() - w, ms += now() - t;
                if (n < pictures - checks && !(s == REORDERED && n == pictures / 2)) continue;
                failed += !picture(s, n, true, other);
                [to getBytes:got bytesPerRow:SIDE * 4 fromRegion:MTLRegionMake2D(0, 0, SIDE, SIDE) mipmapLevel:0], [other getBytes:want bytesPerRow:SIDE * 4 fromRegion:MTLRegionMake2D(0, 0, SIDE, SIDE) mipmapLevel:0];
                for (int i = 0; i < SIDE * SIDE; i++) wrong += got[i] != want[i];
            }
            const double each = pictures - FIRST;
            /* one job for a picture of the meshes; streaming has its copy, too, and many need 11 heaps. In the last two scenes there is
             * something new to find out */
            const double most = each * (s == STREAMING ? 2 : s == CROWD ? 11 : 1);
            const bool slow = host_jobs() && s < REORDERED && (waits > most || jobs > most);
            bad += wrong || failed || slow;
            printf("%s %-9s first %d pictures: %lu jobs, %lu waits; then for each: %.2f jobs, %.2f waits, %.1f ms; %u pixels wrong, %u failed\n", wrong || failed ? "FAIL" : slow ? "SLOW" : "ok  ", scenes[s], FIRST, first_jobs, first_waits, jobs / each, waits / each, ms / each, wrong, failed);
        }
    }
    printf("heap_again: %s, %d scenes bad\n", bad ? "FAILED" : "PASSED", bad);
    return bad != 0;
}
