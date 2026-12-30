/* SPDX-License-Identifier: MIT */
/* Shaders that choose among textures and samplers at run time, on this Mac's GPU and on ours: choose PLUGIN.bundle */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <mach/mach.h>
mach_port_t host_service(void);
@interface NSObject (Plugin)
- (id)initWithAcceleratorPort:(mach_port_t)port;
@end
enum { N = 64 };
static NSString *const kHead = @"#include <metal_stdlib>\nusing namespace metal; typedef texture2d<float> T; constexpr sampler near(filter::nearest), smooth(filter::linear, address::repeat);"
    "kernel void k(T a [[texture(0)]], T b [[texture(1)]], T c [[texture(2)]], T d [[texture(3)]], depth2d<float> e [[texture(4)]], depth2d<float> f [[texture(5)]],"
    "sampler s [[sampler(0)]], sampler t [[sampler(1)]], constant uint &m [[buffer(0)]], device float4 *o [[buffer(1)]], uint2 p [[thread_position_in_grid]]) {"
    "const uint w = p.x / 4 + p.y / 4 * m; const float2 u = (float2(p) * 1.37 + .5) / 64; float4 r = 0;";
static const struct { const char *name, *code; } kinds[] = {
    {"one of two", "T x = w & 1 ? a : b; r = x.sample(near, u);"},
    {"one of four, nested", "T x = w & 1 ? (w & 2 ? a : b) : (w & 2 ? c : d); r = x.sample(smooth, u, level(0));"},
    {"by switch", "T x = a; switch (w % 5) { case 1: x = b; break; case 2: x = c; break; case 3: x = d; break; } r = x.sample(smooth, u);"},
    {"changed in a loop", "T x = a; for (uint i = 0; i < 1 + w % 6; i++) { r += x.sample(near, u + i * .1); x = (w >> i) & 1 ? b : i & 1 ? c : x; }"},
    {"two exchanged in a loop", "T x = a, y = b; for (uint i = 0; i < w % 7; i++) { r = r * .5 + x.sample(near, u); T z = x; x = y; y = z; }"},
    {"the sampler", "r = a.sample(w & 1 ? s : t, u * 3);"},
    {"the texture and the sampler", "r = (w & 1 ? a : b).sample(w & 2 ? s : t, u * 3 - 1);"},
    {"read and sizes", "T x = w % 3 ? c : d; r = x.read(p % uint2(x.get_width(), x.get_height())) + float4(x.get_width(), x.get_height(), x.get_num_mip_levels(), 0);"},
    {"gather", "r = (w & 1 ? a : d).gather(smooth, u, int2(0), component::y);"},
    {"depth", "depth2d<float> x = w & 1 ? e : f; r.x = x.sample(near, u); r.y = x.sample_compare(smooth, u, .5);"},
    {"in two branches", "T x = w & 1 ? a : b; if (w & 2) r = x.sample(near, u) * 2; else r = x.sample(smooth, u.yx).zyxw;"},
};
static int run(id<MTLDevice> d, const char *code, float *out) {
    NSError *e = nil;
    id<MTLLibrary> l = [d newLibraryWithSource:[NSString stringWithFormat:@"%@%s o[p.x + p.y * 64] = r; }", kHead, code] options:nil error:&e];
    id<MTLComputePipelineState> ps = l ? [d newComputePipelineStateWithFunction:[l newFunctionWithName:@"k"] error:&e] : nil;
    if (!ps) return printf("  %s: %s\n", d.name.UTF8String, e.localizedDescription.UTF8String), 0;
    id<MTLCommandBuffer> cb = [[d newCommandQueue] commandBuffer];
    id<MTLComputeCommandEncoder> q = [cb computeCommandEncoder];
    [q setComputePipelineState:ps];
    for (int i = 0; i < 6; i++) {
        const int w = 32 << (i & 1), h = 16 << (i % 3);
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:i < 4 ? MTLPixelFormatRGBA8Unorm : MTLPixelFormatDepth32Float width:w height:h mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead, td.storageMode = i < 4 ? MTLStorageModeShared : MTLStorageModePrivate;
        id<MTLTexture> t = [d newTextureWithDescriptor:td];
        uint32_t *px = malloc(w * h * 4);
        for (int k = 0; k < w * h; k++) {
            const uint32_t v = (k * 2654435761u + i * 40503u) ^ (k >> 3) * 97;
            px[k] = v;
            if (i > 3) ((float *)px)[k] = (v >> 8 & 0xffff) / 65535.f;
        }
        if (i < 4) [t replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:px bytesPerRow:w * 4];
        else {
            id<MTLCommandBuffer> up = [[d newCommandQueue] commandBuffer];
            id<MTLBlitCommandEncoder> b = [up blitCommandEncoder];
            [b copyFromBuffer:[d newBufferWithBytes:px length:w * h * 4 options:0] sourceOffset:0 sourceBytesPerRow:w * 4 sourceBytesPerImage:w * h * 4 sourceSize:MTLSizeMake(w, h, 1) toTexture:t destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
            [b endEncoding], [up commit], [up waitUntilCompleted];
        }
        [q setTexture:t atIndex:i], free(px);
    }
    for (int i = 0; i < 2; i++) {
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = sd.magFilter = i ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest, sd.sAddressMode = i ? MTLSamplerAddressModeMirrorRepeat : MTLSamplerAddressModeClampToEdge;
        [q setSamplerState:[d newSamplerStateWithDescriptor:sd] atIndex:i];
    }
    const uint32_t m = 3;
    id<MTLBuffer> o = [d newBufferWithLength:N * N * 16 options:0];
    [q setBytes:&m length:4 atIndex:0], [q setBuffer:o offset:0 atIndex:1];
    [q dispatchThreads:MTLSizeMake(N, N, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)], [q endEncoding], [cb commit], [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) return printf("  %s: %s\n", d.name.UTF8String, cb.error.localizedDescription.UTF8String), 0;
    memcpy(out, o.contents, N * N * 16);
    return 1;
}
int main(int argc, char **argv) {
    static float x[2][N * N * 4];
    int bad = 0;
    setvbuf(stdout, NULL, _IOLBF, 0), setenv("MALUM_G77_APP", "1", 0);
    @autoreleasepool {
        NSBundle *b = [NSBundle bundleWithPath:@(argc > 1 ? argv[1] : "")];
        id<MTLDevice> ours = [b load] ? [[b.principalClass alloc] initWithAcceleratorPort:host_service()] : nil, apple = MTLCreateSystemDefaultDevice();
        if (!ours) return printf("no plug-in\n"), 2;
        for (unsigned k = 0; k < sizeof(kinds) / sizeof(kinds[0]); k++) {
            const int ok = run(apple, kinds[k].code, x[0]) && run(ours, kinds[k].code, x[1]);
            int off = 0, lit = 0;
            float most = 0;
            for (int i = 0; ok && i < N * N * 4; i++) {
                const float v = fabsf(x[0][i] - x[1][i]);
                lit += x[0][i] != 0, off += !(v <= .012f);
                if (!(v <= most)) most = v;
            }
            printf("%s: %d of %d values off, at most %.4f%s\n", kinds[k].name, off, lit, most, ok && !off && lit ? "" : "  WRONG"), bad += !ok || off || !lit;
        }
    }
    printf("textures chosen at run time: %s\n", bad ? "FAILED" : "PASSED");
    return bad != 0;
}
