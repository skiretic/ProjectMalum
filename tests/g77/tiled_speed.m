/* tiled_speed: how fast textures are sampled, by format, angle and scale. For a device: run it with MALUM_TILED=0, 1 and 3 and compare.
 *   tiled_speed PLUGIN.bundle|- OUT [SECONDS]     one line for each case: pictures a second, milliseconds of the GPU for each, a sum of the last picture;
 *                                                 OUT gets the last pictures, which must be the same in all modes
 * A picture is 1334x750 with 6 layers over each other, each from one of 8 textures of 1024x1024 with their levels. Nothing is shown.
 * SPDX-License-Identifier: MIT */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <mach/mach_time.h>
#ifdef DEVICE
#include <IOKit/IOKitLib.h>
static mach_port_t host_service(void) { return IOServiceGetMatchingService(0, IOServiceMatching("IOAccelerator")); }
#else
mach_port_t host_service(void);
#endif
@interface NSObject (Plugin)
- (id)initWithAcceleratorPort:(mach_port_t)port;
@end
enum { TEXTURES = 8, LAYERS = 6, WARM = 12 };
static int W = 1334, H = 750, N = 1024;
static NSString *const src = @"#include <metal_stdlib>\nusing namespace metal;\n"
    "struct U{float2 x,y,o;};struct V{float4 at[[position]];float2 p;};\n"
    "vertex V v(uint i[[vertex_id]],constant U&u[[buffer(0)]]){V o;float2 p=float2(i&1,i>>1)*2;o.at=float4(p*2-1,0,1);o.p=u.o+p.x*u.x+p.y*u.y;return o;}\n"
    "fragment float4 f(V in[[stage_in]],texture2d<float> t[[texture(0)]]){constexpr sampler s(filter::linear,mip_filter::linear,address::repeat);return float4(t.sample(s,in.p).rgb,.5);}\n";
static double now(void) {
    static mach_timebase_info_data_t t;
    if (!t.denom) mach_timebase_info(&t);
    return mach_absolute_time() * (double)t.numer / t.denom / 1e9;
}
int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0), setenv("MALUM_G77_APP", "1", 0);
    if (argc < 3) return printf("see the top of tiled_speed.m\n"), 2;
    const double seconds = argc > 3 ? atof(argv[3]) : 3;
    if (getenv("SMALL")) W = 133, H = 75, N = 256; /* for the software GPU */
    @autoreleasepool {
        id<MTLDevice> d;
        NSError *e = nil;
        if (strcmp(argv[1], "-")) {
            NSBundle *b = [NSBundle bundleWithPath:@(argv[1])];
            if (![b loadAndReturnError:&e]) return printf("%s\n", e.description.UTF8String), 2;
            d = [[b.principalClass alloc] initWithAcceleratorPort:host_service()];
        } else d = MTLCreateSystemDefaultDevice();
        id<MTLLibrary> l = [d newLibraryWithSource:src options:nil error:&e];
        MTLRenderPipelineDescriptor *p = [MTLRenderPipelineDescriptor new];
        p.vertexFunction = [l newFunctionWithName:@"v"], p.fragmentFunction = [l newFunctionWithName:@"f"];
        MTLRenderPipelineColorAttachmentDescriptor *a = p.colorAttachments[0];
        a.pixelFormat = MTLPixelFormatBGRA8Unorm, a.blendingEnabled = YES, a.sourceRGBBlendFactor = MTLBlendFactorSourceAlpha, a.destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        id<MTLRenderPipelineState> pipe = l ? [d newRenderPipelineStateWithDescriptor:p error:&e] : nil;
        if (!pipe) return printf("no pipeline: %s\n", e.localizedDescription.UTF8String), 2;
        id<MTLCommandQueue> q = [d newCommandQueue];
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:W height:H mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget, td.storageMode = MTLStorageModeShared;
        id<MTLTexture> to = [d newTextureWithDescriptor:td];
        NSMutableData *all = [NSMutableData data];
        static const struct { const char *name; MTLPixelFormat f; int bytes; } formats[] = {{"R8", MTLPixelFormatR8Unorm, 1}, {"RGBA8", MTLPixelFormatRGBA8Unorm, 4}, {"RGBA16F", MTLPixelFormatRGBA16Float, 8}};
        static const struct { const char *name; float angle, scale, squeeze; } ways[] = {{"upright", 0, 1, 1}, {"turned 30", 30, 1.4, 1}, {"turned 90", 90, 1, 1}, {"floor", 90, 1, .25}, {"magnified", 20, .4, 1}};
        int bad = 0;
        for (int f = 0; f < 3; f++) @autoreleasepool {
            id<MTLTexture> t[TEXTURES];
            const int n = formats[f].bytes;
            for (int i = 0; i < TEXTURES; i++) { /* patches of color with a little noise, as in a game: noise alone can't be compressed */
                MTLTextureDescriptor *x = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:formats[f].f width:N height:N mipmapped:YES];
                x.usage = MTLTextureUsageShaderRead, x.storageMode = MTLStorageModeShared;
                t[i] = [[d newTextureWithDescriptor:x] autorelease];
                unsigned seed = i + 1;
                uint8_t *b = malloc((size_t)N * N * n);
                for (int lv = 0; N >> lv; lv++) {
                    const int w = N >> lv;
                    for (int y = 0; y < w; y++) for (int z = 0; z < w; z++) for (int c = 0; c < (n == 8 ? 4 : n); c++) {
                        const int v = (((z << lv) / 23 * 37 ^ (y << lv) / 31 * 53) + c * 60 + i * 20 & 191) + rand_r(&seed) % 6;
                        if (n == 8) ((__fp16 *)b)[4 * ((size_t)y * w + z) + c] = v / 255.f; else b[n * ((size_t)y * w + z) + c] = v;
                    }
                    [t[i] replaceRegion:MTLRegionMake2D(0, 0, w, w) mipmapLevel:lv withBytes:b bytesPerRow:w * n];
                }
                free(b);
            }
            for (int way = 0; way < 5; way++) @autoreleasepool {
                __block double gpu = 0;
                __block int failed = 0;
                dispatch_semaphore_t room = dispatch_semaphore_create(2);
                id<MTLCommandBuffer> last = nil;
                double began = 0, ends = 0;
                int pictures = 0;
                for (int k = 0;; k++) @autoreleasepool {
                    if (k == WARM) [last waitUntilCompleted], gpu = 0, began = now(), ends = began + seconds;
                    if (k > WARM && now() >= ends) break;
                    const bool counts = k >= WARM;
                    dispatch_semaphore_wait(room, DISPATCH_TIME_FOREVER);
                    MTLRenderPassDescriptor *r = [MTLRenderPassDescriptor renderPassDescriptor];
                    r.colorAttachments[0].texture = to, r.colorAttachments[0].loadAction = MTLLoadActionClear, r.colorAttachments[0].storeAction = MTLStoreActionStore;
                    id<MTLCommandBuffer> cb = [q commandBuffer];
                    id<MTLRenderCommandEncoder> c = [cb renderCommandEncoderWithDescriptor:r];
                    [c setRenderPipelineState:pipe];
                    for (int i = 0; i < LAYERS; i++) {
                        const float s = ways[way].scale / N, g = (ways[way].angle + 2 * i) * M_PI / 180, z = ways[way].squeeze;
                        const float u[6] = {W * s * cosf(g), W * s * sinf(g), -H * s * z * sinf(g), H * s * z * cosf(g), i * .37f, i * .21f};
                        [c setVertexBytes:u length:sizeof(u) atIndex:0], [c setFragmentTexture:t[(i + way) % TEXTURES] atIndex:0], [c drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                    }
                    [c endEncoding];
                    [cb addCompletedHandler:^(id<MTLCommandBuffer> x) { if (counts) gpu += x.GPUEndTime - x.GPUStartTime; failed += x.status != MTLCommandBufferStatusCompleted; dispatch_semaphore_signal(room); }];
                    [cb commit], [last release], last = [cb retain], pictures += counts;
                }
                [last waitUntilCompleted];
                const double took = now() - began;
                dispatch_semaphore_wait(room, DISPATCH_TIME_FOREVER), dispatch_semaphore_wait(room, DISPATCH_TIME_FOREVER); /* all handlers have run */
                dispatch_semaphore_signal(room), dispatch_semaphore_signal(room);
                NSMutableData *v = [NSMutableData dataWithLength:W * H * 4];
                [to getBytes:v.mutableBytes bytesPerRow:W * 4 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
                uint32_t sum = 2166136261u;
                for (size_t i = 0; i < v.length; i++) sum = (sum ^ ((const uint8_t *)v.bytes)[i]) * 16777619u;
                printf("%-8s %-10s %7.1f pictures/s  %6.2f ms of the GPU  sum %08x%s\n", formats[f].name, ways[way].name, pictures / took, 1000 * gpu / MAX(pictures, 1), sum, failed ? "  FAILED JOBS" : "");
                bad += failed, [all appendData:v], [last release], dispatch_release(room);
            }
        }
        [all writeToFile:@(argv[2]) atomically:NO];
        return printf("tiled_speed: %s\n", bad ? "FAILED" : "all completed"), bad != 0;
    }
}
