/* SPDX-License-Identifier: MIT */
/* many_buffers: a native Metal program that draws like a 3D scene, for minutes. Each object has its own vertices, indices and constants, and one
 * of 24 textures with levels; depth, blending, one pass of 1024x1024 for a picture, three pictures under way at most, nothing on the screen.
 *   many_buffers PLUGIN.bundle|- SECONDS [OBJECTS [LINE]]     OBJECTS: 500 if not given, 1000 at most. LINE: a line for so many seconds, 30 if not given
 * Prints pictures a second, the program's processor time for one, and that of the thread that encodes. The scene repeats after 32 pictures; one that
 * isn't what it was the first time is WRONG. Exit code 1: one was, or a command buffer failed.
 * MALUM_PASS_TABLE=0: a pass looks for its buffers one after the other, as before mfcs/pass_buffers.inc. */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <dispatch/dispatch.h>
#include <sys/resource.h>
#include <time.h>
#ifdef DEVICE
#include <IOKit/IOKitLib.h>
/* SIMULATED: with libhostgpu.dylib inserted */
static mach_port_t host_service(void) { return getenv("SIMULATED") ? 0x6893 : IOServiceGetMatchingService(0, IOServiceMatching("IOAccelerator")); }
#else
mach_port_t host_service(void);
#endif
@interface NSObject (Plugin)
- (id)initWithAcceleratorPort:(mach_port_t)port;
@end
enum { SIDE = 1024, TEXTURES = 24, UNDER_WAY = 3, REPEAT = 32, RINGS = 12, AROUND = 16, MOST = 1000 };
static NSString *const src = @"#include <metal_stdlib>\nusing namespace metal;\n"
    "struct C{float4 place;float4 color;float4 turn;};struct P{packed_float3 at,normal;packed_float2 uv;};\n"
    "struct V{float4 at[[position]];float3 normal;float2 uv;};\n"
    "vertex V v(uint i[[vertex_id]],device const P *p[[buffer(0)]],constant C &c[[buffer(1)]],constant float &wide[[buffer(2)]]){V o;float3 a=p[i].at,n=p[i].normal;\n"
    " float2x2 r=float2x2(c.turn.x,c.turn.y,-c.turn.y,c.turn.x);a.xz=r*a.xz;n.xz=r*n.xz;a=a*c.place.w+c.place.xyz;o.at=float4(a.xy*wide,a.z*.5+.5,1);o.normal=n;o.uv=p[i].uv;return o;}\n"
    "fragment float4 f(V in[[stage_in]],constant C &c[[buffer(1)]],texture2d<float> t[[texture(0)]],sampler s[[sampler(0)]]){\n"
    " float l=.3+.7*saturate(dot(normalize(in.normal),float3(.4,.6,-.69)));return float4(t.sample(s,in.uv).rgb*c.color.rgb*l,c.color.a);}\n";
struct constants { float place[4], color[4], turn[4]; };
struct point { float at[3], normal[3], uv[2]; };
static double now(clockid_t c) { struct timespec t; clock_gettime(c, &t); return t.tv_sec + t.tv_nsec * 1e-9; }
static uint64_t hash(const uint32_t *p, size_t n) { uint64_t h = 14695981039346656037ull; for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 1099511628211ull; return h; }
int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0), setenv("MALUM_G77_APP", "1", 0);
    const double seconds = argc > 2 ? atof(argv[2]) : 0, line = argc > 4 ? atof(argv[4]) : 30;
    const int objects = argc > 3 ? atoi(argv[3]) : 500;
    if (seconds <= 0 || line <= 0 || objects < 1 || objects > MOST) return printf("see the top of many_buffers.m\n"), 2;
    static id<MTLBuffer> points[MOST], indices[MOST], numbers[UNDER_WAY][MOST];
    static uint64_t first[REPEAT];
    static _Atomic int failed;
    int wrong = 0;
    @autoreleasepool {
        id<MTLDevice> d;
        NSError *e = nil;
        if (strcmp(argv[1], "-")) {
            NSBundle *b = [NSBundle bundleWithPath:@(argv[1])];
            if (![b loadAndReturnError:&e]) return printf("%s\n", e.description.UTF8String), 2;
            d = [[b.principalClass alloc] initWithAcceleratorPort:host_service()];
        } else d = MTLCreateSystemDefaultDevice();
        id<MTLLibrary> l = [d newLibraryWithSource:src options:nil error:&e];
        MTLRenderPipelineDescriptor *p = [[MTLRenderPipelineDescriptor alloc] init];
        p.vertexFunction = [l newFunctionWithName:@"v"], p.fragmentFunction = [l newFunctionWithName:@"f"], p.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        p.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm, p.colorAttachments[0].blendingEnabled = YES;
        p.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha, p.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        id<MTLRenderPipelineState> state = l ? [d newRenderPipelineStateWithDescriptor:p error:&e] : nil;
        if (!state) return printf("no pipeline: %s\n", e.localizedDescription.UTF8String), 2;
        MTLDepthStencilDescriptor *z = [[MTLDepthStencilDescriptor alloc] init];
        z.depthCompareFunction = MTLCompareFunctionLess, z.depthWriteEnabled = YES;
        id<MTLDepthStencilState> depth = [d newDepthStencilStateWithDescriptor:z];
        MTLSamplerDescriptor *s = [[MTLSamplerDescriptor alloc] init];
        s.minFilter = s.magFilter = MTLSamplerMinMagFilterLinear, s.mipFilter = MTLSamplerMipFilterLinear, s.sAddressMode = s.tAddressMode = MTLSamplerAddressModeRepeat;
        id<MTLSamplerState> sampler = [d newSamplerStateWithDescriptor:s];
        unsigned seed = 5;
#define CHANCE ((float)(rand_r(&seed) % 1000) / 1000)
        id<MTLTexture> picture[TEXTURES];
        for (int i = 0; i < TEXTURES; i++) {
            MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:128 height:128 mipmapped:YES];
            t.usage = MTLTextureUsageShaderRead, picture[i] = [d newTextureWithDescriptor:t];
            const uint32_t a = 0xff000000u | rand_r(&seed), b = 0xff000000u | rand_r(&seed);
            for (int m = 0; m < 8; m++) {
                static uint32_t px[128 * 128];
                const int n = 128 >> m;
                for (int k = 0; k < n * n; k++) px[k] = ((k % n << m) / 16 + (k / n << m) / 16) & 1 ? a : b;
                [picture[i] replaceRegion:MTLRegionMake2D(0, 0, n, n) mipmapLevel:m withBytes:px bytesPerRow:n * 4];
            }
        }
        for (int o = 0; o < objects; o++) { /* balls with a dent, 192 triangles each and more */
            points[o] = [d newBufferWithLength:(RINGS + 1) * (AROUND + 1) * sizeof(struct point) options:0], indices[o] = [d newBufferWithLength:RINGS * AROUND * 12 options:0];
            struct point *q = points[o].contents;
            uint16_t *x = indices[o].contents;
            const float dent = CHANCE * .4f;
            for (int r = 0; r <= RINGS; r++) for (int a = 0; a <= AROUND; a++, q++) {
                const float up = M_PI * r / RINGS, side = 2 * M_PI * a / AROUND, n[3] = {sinf(up) * cosf(side), cosf(up), sinf(up) * sinf(side)}, far = 1 - dent * powf(sinf(up), 4);
                for (int k = 0; k < 3; k++) q->at[k] = n[k] * far, q->normal[k] = n[k];
                q->uv[0] = 2.f * a / AROUND, q->uv[1] = (float)r / RINGS;
            }
            for (int r = 0; r < RINGS; r++) for (int a = 0; a < AROUND; a++) {
                const uint16_t k = r * (AROUND + 1) + a, u = k + AROUND + 1, six[] = {k, k + 1, u, u, k + 1, u + 1};
                memcpy(x, six, 12), x += 6;
            }
            for (int w = 0; w < UNDER_WAY; w++) numbers[w][o] = [d newBufferWithLength:sizeof(struct constants) options:0];
        }
        id<MTLTexture> to[UNDER_WAY], deep[UNDER_WAY];
        for (int w = 0; w < UNDER_WAY; w++) {
            MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:SIDE height:SIDE mipmapped:NO];
            t.usage = MTLTextureUsageRenderTarget, t.storageMode = MTLStorageModeShared, to[w] = [d newTextureWithDescriptor:t];
            t.pixelFormat = MTLPixelFormatDepth32Float, t.storageMode = MTLStorageModePrivate, deep[w] = [d newTextureWithDescriptor:t];
        }
        id<MTLCommandQueue> q = [d newCommandQueue];
        dispatch_semaphore_t room = dispatch_semaphore_create(UNDER_WAY);
        id<MTLCommandBuffer> last[UNDER_WAY] = {nil};
        static uint32_t px[SIDE * SIDE];
        const double start = now(CLOCK_MONOTONIC);
        double t0 = start, cpu0 = now(CLOCK_PROCESS_CPUTIME_ID), encode = 0;
        unsigned n = 0, n0 = 0;
        int said = 0;
        for (;; n++) @autoreleasepool {
            const int w = n % UNDER_WAY;
            const double t = now(CLOCK_MONOTONIC), cpu = now(CLOCK_PROCESS_CPUTIME_ID);
            if (t - t0 >= line || t - start >= seconds) {
                if (t - t0 >= line / 2 || !said)
                    printf("+%.0f s: %.1f pictures/s, processor %.2f ms each, encoding %.2f ms, wrong %d, failed %d\n", t - start, (n - n0) / (t - t0), (cpu - cpu0) * 1e3 / MAX(n - n0, 1u), encode * 1e3 / MAX(n - n0, 1u), wrong, failed), said = 1;
                t0 = t, cpu0 = cpu, n0 = n, encode = 0;
                if (t - start >= seconds) break;
            }
            dispatch_semaphore_wait(room, DISPATCH_TIME_FOREVER);
            /* the first round of the scene is what later ones are compared with; then one in 32 pictures, each time the next one of the scene */
            const unsigned before = n - UNDER_WAY, scene_before = before % REPEAT;
            if (last[w]) {
                [last[w] waitUntilCompleted], [last[w] release];
                if (before < REPEAT || before / REPEAT % REPEAT == scene_before) {
                    [to[w] getBytes:px bytesPerRow:SIDE * 4 fromRegion:MTLRegionMake2D(0, 0, SIDE, SIDE) mipmapLevel:0];
                    const uint64_t h = hash(px, SIDE * SIDE);
                    if (before < REPEAT) first[scene_before] = h;
                    else if (h != first[scene_before] && wrong++ < 5) printf("picture %u: WRONG\n", before);
                }
            }
            const double e0 = now(CLOCK_THREAD_CPUTIME_ID);
            const float time = (n % REPEAT) * (float)(2 * M_PI / REPEAT), wide = .95f;
            unsigned place = 9;
            for (int o = 0; o < objects; o++) {
                float c[8];
                for (int k = 0; k < 8; k++) c[k] = (float)(rand_r(&place) % 1000) / 1000;
                *(struct constants *)numbers[w][o].contents = (struct constants){{1.8f * c[0] - .9f + .08f * sinf(time + 6 * c[1]), 1.8f * c[2] - .9f, 1.8f * c[3] - .9f, .02f + .05f * c[4]},
                    {.4f + .6f * c[5], .4f + .6f * c[6], .4f + .6f * c[7], o % 10 ? 1 : .5f}, {cosf(time + 6 * c[4]), sinf(time + 6 * c[4])}};
            }
            MTLRenderPassDescriptor *r = [MTLRenderPassDescriptor renderPassDescriptor];
            r.colorAttachments[0].texture = to[w], r.colorAttachments[0].loadAction = MTLLoadActionClear, r.colorAttachments[0].storeAction = MTLStoreActionStore, r.colorAttachments[0].clearColor = MTLClearColorMake(.05, .1, .2, 1);
            r.depthAttachment.texture = deep[w], r.depthAttachment.loadAction = MTLLoadActionClear, r.depthAttachment.storeAction = MTLStoreActionDontCare, r.depthAttachment.clearDepth = 1;
            id<MTLCommandBuffer> cb = [[q commandBuffer] retain];
            id<MTLRenderCommandEncoder> c = [cb renderCommandEncoderWithDescriptor:r];
            [c setRenderPipelineState:state], [c setDepthStencilState:depth], [c setFragmentSamplerState:sampler atIndex:0], [c setVertexBytes:&wide length:4 atIndex:2];
            for (int o = 0; o < objects; o++) {
                [c setVertexBuffer:points[o] offset:0 atIndex:0], [c setVertexBuffer:numbers[w][o] offset:0 atIndex:1], [c setFragmentBuffer:numbers[w][o] offset:0 atIndex:1], [c setFragmentTexture:picture[o % TEXTURES] atIndex:0];
                [c drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:RINGS * AROUND * 6 indexType:MTLIndexTypeUInt16 indexBuffer:indices[o] indexBufferOffset:0];
            }
            [c endEncoding];
            [cb addCompletedHandler:^(id<MTLCommandBuffer> b) {
                if (b.status != MTLCommandBufferStatusCompleted && !failed++) printf("failed: %s\n", b.error.localizedDescription.UTF8String);
                dispatch_semaphore_signal(room);
            }];
            [cb commit], last[w] = cb, encode += now(CLOCK_THREAD_CPUTIME_ID) - e0;
        }
        for (int w = 0; w < UNDER_WAY; w++) [last[w] waitUntilCompleted];
        printf("%s: %d objects, %u pictures in %.0f s, %d wrong, %d failed\n", wrong || failed ? "FAILED" : "PASSED", objects, n, now(CLOCK_MONOTONIC) - start, wrong, failed);
    }
    return wrong || failed;
}
