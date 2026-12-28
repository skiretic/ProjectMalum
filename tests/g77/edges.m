/* The shared edge of two triangles: a card, facing the viewer and tilted, in perspective, with varyings, derivatives and textures. In the blocks of
 * 2x2 pixels that an edge cuts, the pixels outside of a triangle run its shader too, for the derivatives.
 *   edges save FILE                     this Mac's GPU draws; the pictures go to FILE
 *   edges check FILE PLUGIN.bundle      the plug-in draws, on the software GPU
 *   edges-device check FILE [BUNDLE]    a macOS on the handheld: with the plug-in it has, or with this one, which need not be installed
 * One line for each picture that is off, 'edge' being pixels in blocks that an edge cuts and 'inside' the others. */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <mach/mach.h>
#ifdef DEVICE
#include <IOKit/IOKitLib.h>
static mach_port_t host_service(void) { return IOServiceGetMatchingService(0, IOServiceMatching("IOAccelerator")); }
#else
mach_port_t host_service(void);
#endif
@interface NSObject (Plugin)
- (id)initWithAcceleratorPort:(mach_port_t)port;
@end
enum { S = 256, POSES = 3, KINDS = 7, PICTURES = POSES * KINDS * 4 };
static const char *poses[POSES] = {"facing", "tilted", "steep"};
static const char *kinds[KINDS] = {"varyings", "9 varyings", "derivatives", "mipmaps", "one level", "light", "half floats"};
static NSString *source = @"#include <metal_stdlib>\nusing namespace metal; struct V { float4 p [[position]]; float2 t; float3 n; float4 c; };"
    "vertex V v(uint i [[vertex_id]], constant float4x4 &m [[buffer(0)]]) { const float2 a[6] = {{-1, -1}, {1, -1}, {-1, 1}, {-1, 1}, {1, -1}, {1, 1}};"
    " float2 q = a[i]; V o; o.p = m * float4(q, 0, 1); o.t = q * .5 + .5; o.n = float3(q * .5, 1); o.c = float4(q.x * .5 + .5, .5 - q.y * .5, q.x * q.y * .25 + .5, 1); return o; }"
    "constant float4 card = float4(.14, .27, .25, 1);"
    "fragment float4 f0(V in [[stage_in]]) { return float4(in.t, .5, 1); }"
    "fragment float4 f1(V in [[stage_in]]) { return float4(in.t.x * .5 + in.n.x * .5 + .25, in.t.y * .5 + in.c.y * .5, in.n.z * .25 + in.c.z * .5, 1); }"
    "fragment float4 f2(V in [[stage_in]]) { return float4(abs(dfdx(in.t.x)), abs(dfdy(in.t.y)), abs(dfdx(in.t.y)) + abs(dfdy(in.t.x)), 1) * float4(50, 50, 50, 1); }"
    "fragment float4 f3(V in [[stage_in]], texture2d<float> t [[texture(0)]]) { constexpr sampler s(filter::linear, mip_filter::linear, address::repeat); return t.sample(s, in.t * 4); }"
    "fragment float4 f4(V in [[stage_in]], texture2d<float> t [[texture(1)]]) { constexpr sampler s(filter::linear); return t.sample(s, in.t); }"
    "fragment float4 f5(V in [[stage_in]]) { float3 n = normalize(in.n), l = normalize(float3(3, 4, 6) - in.c.xyz); return float4(card.xyz * (saturate(dot(n, l)) + .3) * 2, 1); }"
    "fragment half4 f6(V in [[stage_in]], texture2d<half> t [[texture(1)]]) { constexpr sampler s(filter::linear); half4 c = t.sample(s, in.t); half3 n = normalize(half3(in.n)); return half4(c.rgb * n.z * .5h + half3(card.xyz) * .5h, 1); }";
/* rotation about y and x, 3 away, perspective */
static void pose(int k, float *m) {
    const float y = k == 0 ? 0 : k == 1 ? .6f : 1.2f, x = k == 0 ? 0 : k == 1 ? .4f : .25f, f = 2.2f, n = .5f, far = 10;
    const float r[3][2] = {{cosf(y), 0}, {sinf(x) * sinf(y), cosf(x)}, {-cosf(x) * sinf(y), sinf(x)}};
    memset(m, 0, 64);
    for (int c = 0; c < 2; c++) m[4 * c] = f * r[0][c], m[4 * c + 1] = f * r[1][c], m[4 * c + 2] = -r[2][c] * far / (far - n), m[4 * c + 3] = -r[2][c];
    m[14] = 3 * far / (far - n) - n * far / (far - n), m[15] = 3;
}
static int draw(id<MTLDevice> d, uint32_t *out) {
    NSError *e = nil;
    id<MTLLibrary> l = [d newLibraryWithSource:source options:nil error:&e];
    if (!l) return printf("no library: %s\n", e.description.UTF8String), 0;
    id<MTLCommandQueue> queue = [d newCommandQueue];
    id<MTLTexture> t[2];
    for (int n = 0; n < 2; n++) { /* each level its own colour, so a wrong one shows; and a smooth picture */
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:64 height:64 mipmapped:!n];
        td.usage = MTLTextureUsageShaderRead, t[n] = [d newTextureWithDescriptor:td];
        for (int level = 0; level < (n ? 1 : 7); level++) {
            uint32_t p[64 * 64];
            const int w = 64 >> level;
            for (int i = 0; i < w * w; i++) p[i] = n ? 0xff000000 | (i % w * 3 + 32) | (i / w * 3 + 32) << 8 | 0x800000 : 0xff000000 | level * 36 | (255 - level * 36) << 8 | 0x400000;
            [t[n] replaceRegion:MTLRegionMake2D(0, 0, w, w) mipmapLevel:level withBytes:p bytesPerRow:w * 4];
        }
    }
    for (int n = 0; n < PICTURES; n++) @autoreleasepool {
        const int samples = n & 1 ? 4 : 1, depth = n >> 1 & 1, kind = n / 4 % KINDS;
        MTLRenderPipelineDescriptor *pd = [[MTLRenderPipelineDescriptor new] autorelease];
        pd.vertexFunction = [l newFunctionWithName:@"v"], pd.fragmentFunction = [l newFunctionWithName:[NSString stringWithFormat:@"f%d", kind]], pd.rasterSampleCount = samples;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        if (depth) pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> p = [d newRenderPipelineStateWithDescriptor:pd error:&e];
        if (!p) return printf("no pipeline: %s\n", e.description.UTF8String), 0;
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:S height:S mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget, td.storageMode = MTLStorageModePrivate;
        id<MTLTexture> one = [d newTextureWithDescriptor:td], many = one, z = nil;
        if (samples > 1) td.textureType = MTLTextureType2DMultisample, td.sampleCount = samples, many = [d newTextureWithDescriptor:td];
        MTLRenderPassDescriptor *r = [MTLRenderPassDescriptor renderPassDescriptor];
        MTLRenderPassColorAttachmentDescriptor *a = r.colorAttachments[0];
        a.texture = many, a.loadAction = MTLLoadActionClear, a.clearColor = MTLClearColorMake(1, 1, 1, 1), a.storeAction = samples > 1 ? MTLStoreActionMultisampleResolve : MTLStoreActionStore;
        if (samples > 1) a.resolveTexture = one;
        if (depth) {
            td.pixelFormat = MTLPixelFormatDepth32Float, z = [d newTextureWithDescriptor:td];
            r.depthAttachment.texture = z, r.depthAttachment.loadAction = MTLLoadActionClear, r.depthAttachment.clearDepth = 1, r.depthAttachment.storeAction = MTLStoreActionDontCare;
        }
        id<MTLCommandBuffer> b = [queue commandBuffer];
        id<MTLRenderCommandEncoder> q = [b renderCommandEncoderWithDescriptor:r];
        float m[16];
        pose(n / 4 / KINDS, m);
        [q setRenderPipelineState:p], [q setVertexBytes:m length:64 atIndex:0], [q setFragmentTexture:t[0] atIndex:0], [q setFragmentTexture:t[1] atIndex:1];
        if (depth) {
            MTLDepthStencilDescriptor *dd = [[MTLDepthStencilDescriptor new] autorelease];
            dd.depthCompareFunction = MTLCompareFunctionLess, dd.depthWriteEnabled = YES, [q setDepthStencilState:[d newDepthStencilStateWithDescriptor:dd]];
        }
        [q drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6], [q endEncoding];
        id<MTLBuffer> o = [d newBufferWithLength:S * S * 4 options:MTLResourceStorageModeShared];
        id<MTLBlitCommandEncoder> w = [b blitCommandEncoder];
        [w copyFromTexture:one sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(S, S, 1) toBuffer:o destinationOffset:0 destinationBytesPerRow:S * 4 destinationBytesPerImage:S * S * 4];
        [w endEncoding], [b commit], [b waitUntilCompleted];
        if (b.status != MTLCommandBufferStatusCompleted) return printf("failed: %s\n", b.error.description.UTF8String), 0;
        memcpy(out + n * S * S, o.contents, S * S * 4);
    }
    return 1;
}
/* 1: an edge cuts the block of this pixel, or runs next to it */
static uint8_t cut[POSES][S * S];
static void edges(void) {
    for (int k = 0; k < POSES; k++) {
        float m[16], c[4][2];
        pose(k, m);
        for (int i = 0; i < 4; i++) {
            const float x = i & 1 ? 1 : -1, y = i & 2 ? 1 : -1, w = m[3] * x + m[7] * y + m[15];
            c[i][0] = ((m[0] * x + m[4] * y) / w * .5f + .5f) * S, c[i][1] = (.5f - (m[1] * x + m[5] * y) / w * .5f) * S;
        }
        static const int e[5][2] = {{0, 1}, {0, 2}, {1, 3}, {2, 3}, {1, 2}};
        for (int i = 0; i < 5; i++)
            for (int n = 0; n <= 4 * S; n++) {
                const float f = n / (4.f * S);
                const int x = c[e[i][0]][0] * (1 - f) + c[e[i][1]][0] * f, y = c[e[i][0]][1] * (1 - f) + c[e[i][1]][1] * f;
                for (int q = -1; q < 3; q++)
                    for (int p = -1; p < 3; p++) {
                        const int u = (x & ~1) + p, v = (y & ~1) + q;
                        if (u >= 0 && v >= 0 && u < S && v < S) cut[k][v * S + u] = 1;
                    }
            }
    }
}
int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0), setenv("MALUM_G77_APP", "1", 0);
    const size_t bytes = PICTURES * S * S * 4;
    uint32_t *a = calloc(1, bytes), *b = calloc(1, bytes);
    @autoreleasepool {
        if (argc > 2 && !strcmp(argv[1], "save"))
            return !(draw(MTLCreateSystemDefaultDevice(), a) && [[NSData dataWithBytes:a length:bytes] writeToFile:@(argv[2]) atomically:NO]);
        NSData *was = argc > 2 ? [NSData dataWithContentsOfFile:@(argv[2])] : nil;
        if (was.length != bytes) return printf("no pictures to compare with\n"), 2;
        memcpy(a, was.bytes, bytes), edges();
        id<MTLDevice> d = nil;
#ifdef DEVICE
        if (argc == 3) d = MTLCreateSystemDefaultDevice();
#endif
        NSError *e = nil;
        NSBundle *p = argc > 3 ? [NSBundle bundleWithPath:@(argv[3])] : nil;
        if (p && ![p loadAndReturnError:&e]) printf("%s\n", e.description.UTF8String);
        if (p) d = [[p.principalClass alloc] initWithAcceleratorPort:host_service()];
        if (!d) return printf("no device\n"), 2;
        printf("%s, MALUM_EDGE '%s'\n", d.name.UTF8String, getenv("MALUM_EDGE") ?: "");
        if (!draw(d, b)) return 2;
    }
    int bad = 0, all = 0;
    for (int n = 0; n < PICTURES; n++) {
        const int k = n / 4 / KINDS, limit = n & 1 ? 40 : 12;
        int off[2] = {0}, shown = 0;
        char first[200] = "";
        for (int i = 0; i < S * S; i++) {
            const uint32_t u = a[n * S * S + i], v = b[n * S * S + i];
            int most = 0;
            for (int c = 0; c < 32; c += 8) most = MAX(most, abs((int)(u >> c & 255) - (int)(v >> c & 255)));
            if (most <= limit) continue;
            off[!cut[k][i]]++;
            if (shown < 5) shown++, snprintf(first + strlen(first), sizeof(first) - strlen(first), " (%d,%d %08x for %08x)", i % S, i / S, v, u);
        }
        all += off[0] + off[1];
        if (off[0] + off[1]) printf("%s, %s, %d samples, depth %s: edge %d, inside %d%s\n", poses[k], kinds[n / 4 % KINDS], n & 1 ? 4 : 1, n & 2 ? "on" : "off", off[0], off[1], first), bad++;
    }
    printf("edges: %d of %d pictures off, %d pixels, %s\n", bad, PICTURES, all, bad ? "FAILED" : "PASSED");
    return bad != 0;
}
