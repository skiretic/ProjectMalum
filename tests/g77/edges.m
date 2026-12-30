/* SPDX-License-Identifier: MIT */
/* "crowd": depth, a card behind drawn first, an indexed mesh, blending, BGRA, and jobs that are not waited for.
 * The shared edge of two triangles: a card, facing the viewer and tilted, in perspective, with varyings, derivatives and textures. In the blocks of
 * 2x2 pixels that an edge cuts, the pixels outside of a triangle run its shader too, for the derivatives.
 *   edges save FILE                     this Mac's GPU draws; the pictures go to FILE
 *   edges check FILE PLUGIN.bundle      the plug-in draws, on the software GPU
 *   edges-device check FILE [BUNDLE]    a macOS on the handheld: with the plug-in it has, or with this one, which need not be installed
 * One line for each picture that is off, 'edge' being pixels in blocks that an edge cuts and 'inside' the others. */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <AppKit/AppKit.h>
#import <SceneKit/SceneKit.h>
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
enum { S = 384, POSES = 3, KINDS = 12, CARDS = POSES * KINDS * 4, SCENES = 4, PICTURES = CARDS + SCENES, OPEN = 8 };
static const char *poses[POSES] = {"facing", "tilted", "steep"};
static const char *kinds[KINDS] = {"varyings", "9 varyings", "derivatives", "mipmaps", "one level", "light", "half floats", "large mipmaps", "anisotropic", "after a branch", "normal map", "many registers"};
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
    "fragment half4 f6(V in [[stage_in]], texture2d<half> t [[texture(1)]]) { constexpr sampler s(filter::linear); half4 c = t.sample(s, in.t); half3 n = normalize(half3(in.n)); return half4(c.rgb * n.z * .5h + half3(card.xyz) * .5h, 1); }"
    "constexpr sampler tri(filter::linear, mip_filter::linear, address::repeat);"
    "fragment float4 f7(V in [[stage_in]], texture2d<float> t [[texture(2)]]) { return t.sample(tri, in.t * 3); }"
    "fragment float4 f8(V in [[stage_in]], texture2d<float> t [[texture(2)]]) { constexpr sampler s(filter::linear, mip_filter::linear, address::clamp_to_edge, max_anisotropy(8)); return t.sample(s, in.t); }"
    "fragment float4 f9(V in [[stage_in]], texture2d<float> t [[texture(2)]]) { float4 c = in.c; if (in.c.z > .5) c = c.yzxw; float4 u = t.sample(tri, in.t * 2); if (u.x > .5) u *= .9; return float4(mix(c.rgb, u.rgb, .7), 1); }"
    "fragment float4 f10(V in [[stage_in]], texture2d<float> t [[texture(2)]], texture2d<float> m [[texture(3)]]) { float3 n = normalize(in.n), a = normalize(cross(float3(0, 1, 0), n)), b = cross(n, a);"
    " float3 q = m.sample(tri, in.t * 2).xyz * 2 - 1; n = normalize(q.x * a + q.y * b + q.z * n); float3 l = normalize(float3(.3, .4, 1)); float h = saturate(dot(n, l)); return float4(t.sample(tri, in.t * 2).rgb * (h * .7 + .2), 1); }"
    "fragment float4 f11(V in [[stage_in]], texture2d<float> t [[texture(2)]], texture2d<float> m [[texture(3)]]) { float4 k[12]; for (int i = 0; i < 12; i += 2) k[i] = t.sample(tri, in.t * (1 + i * .25) + i * .1), k[i + 1] = m.sample(tri, in.t * (1.25 + i * .25) + i * .1);"
    " float4 u = 0; for (int i = 0; i < 12; i++) u += k[i] * k[(i * 5 + 3) % 12].yzxw; return float4(u.rgb / 6, 1); }";
/* rotation about y and x, 3 away, perspective */
static void pose(int k, float *m) {
    const float y = k == 0 ? 0 : k == 1 ? .6f : 1.2f, x = k == 0 ? 0 : k == 1 ? .4f : .25f, f = 2.2f, n = .5f, far = 10;
    const float r[3][2] = {{cosf(y), 0}, {sinf(x) * sinf(y), cosf(x)}, {-cosf(x) * sinf(y), sinf(x)}};
    memset(m, 0, 64);
    for (int c = 0; c < 2; c++) m[4 * c] = f * r[0][c], m[4 * c + 1] = f * r[1][c], m[4 * c + 2] = -r[2][c] * far / (far - n), m[4 * c + 3] = -r[2][c];
    m[14] = 3 * far / (far - n) - n * far / (far - n), m[15] = 3;
}
/* SceneKit: a row of tilted cards with a picture each, lit or not, with one sample or four */
static int scene(id<MTLDevice> d, int n, uint32_t *out) {
    static uint8_t p[256 * 256 * 4];
    for (int i = 0; i < 256 * 256; i++) p[4 * i] = 0x24 + i % 256 / 4, p[4 * i + 1] = 0x45 + i / 256 / 4, p[4 * i + 2] = i % 32 < 16 && i / 256 > 170 ? 0xd0 : 0x40, p[4 * i + 3] = 255;
    uint8_t *planes[1] = {p};
    NSBitmapImageRep *rep = [[[NSBitmapImageRep alloc] initWithBitmapDataPlanes:planes pixelsWide:256 pixelsHigh:256 bitsPerSample:8 samplesPerPixel:4 hasAlpha:YES isPlanar:NO colorSpaceName:NSDeviceRGBColorSpace bytesPerRow:1024 bitsPerPixel:32] autorelease];
    SCNScene *s = [SCNScene scene];
    s.background.contents = [NSColor colorWithSRGBRed:.1 green:.1 blue:.12 alpha:1];
    for (int i = 0; i < 5; i++) {
        SCNNode *card = [SCNNode nodeWithGeometry:[SCNPlane planeWithWidth:1 height:1.4]];
        SCNMaterial *m = card.geometry.firstMaterial;
        m.diffuse.contents = (id)rep.CGImage, m.diffuse.mipFilter = SCNFilterModeLinear, m.doubleSided = YES, m.lightingModelName = n & 2 ? SCNLightingModelBlinn : SCNLightingModelConstant;
        card.position = SCNVector3Make((i - 2) * .9, 0, -fabs(i - 2.) * .5), card.eulerAngles = SCNVector3Make(0, (2 - i) * .5, 0), [s.rootNode addChildNode:card];
    }
    SCNNode *eye = [SCNNode node], *lamp = [SCNNode node];
    eye.camera = [SCNCamera camera], eye.position = SCNVector3Make(0, .2, 3), lamp.light = [SCNLight light], lamp.light.type = SCNLightTypeOmni, lamp.position = SCNVector3Make(1, 2, 6);
    [s.rootNode addChildNode:eye], [s.rootNode addChildNode:lamp];
    SCNRenderer *r = [SCNRenderer rendererWithDevice:d options:nil];
    r.scene = s, r.pointOfView = eye;
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:S height:S mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget, td.storageMode = MTLStorageModePrivate;
    MTLRenderPassDescriptor *q = [MTLRenderPassDescriptor renderPassDescriptor];
    id<MTLTexture> one = [d newTextureWithDescriptor:td];
    q.colorAttachments[0].texture = one, q.colorAttachments[0].loadAction = MTLLoadActionClear, q.colorAttachments[0].storeAction = MTLStoreActionStore;
    if (n & 1) {
        td.textureType = MTLTextureType2DMultisample, td.sampleCount = 4;
        q.colorAttachments[0].texture = [d newTextureWithDescriptor:td], q.colorAttachments[0].resolveTexture = one, q.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
    }
    id<MTLCommandBuffer> b = [[d newCommandQueue] commandBuffer];
    [r renderAtTime:0 viewport:CGRectMake(0, 0, S, S) commandBuffer:b passDescriptor:q];
    id<MTLBuffer> o = [d newBufferWithLength:S * S * 4 options:MTLResourceStorageModeShared];
    id<MTLBlitCommandEncoder> w = [b blitCommandEncoder];
    [w copyFromTexture:one sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(S, S, 1) toBuffer:o destinationOffset:0 destinationBytesPerRow:S * 4 destinationBytesPerImage:S * S * 4];
    [w endEncoding], [b commit], [b waitUntilCompleted];
    if (b.status != MTLCommandBufferStatusCompleted) return printf("scene failed: %s\n", b.error.description.UTF8String), 0;
    return memcpy(out, o.contents, S * S * 4), 1;
}
static int draw(id<MTLDevice> d, uint32_t *out) {
    NSError *e = nil;
    id<MTLLibrary> l = [d newLibraryWithSource:source options:nil error:&e];
    if (!l) return printf("no library: %s\n", e.description.UTF8String), 0;
    id<MTLCommandQueue> queue = [d newCommandQueue];
    id<MTLTexture> t[4];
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
    for (int n = 2; n < 4; n++) { /* 512x512, every level with its own content, smooth */
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:n == 2 ? MTLPixelFormatBGRA8Unorm_sRGB : MTLPixelFormatRGBA8Unorm width:512 height:512 mipmapped:YES];
        td.usage = MTLTextureUsageShaderRead, t[n] = [d newTextureWithDescriptor:td];
        uint32_t *p = malloc(512 * 512 * 4);
        for (int level = 0; level < 10; level++) {
            const int w = 512 >> level;
            for (int i = 0; i < w * w; i++) {
                const float x = (i % w + .5f) / w * 6.2832f, y = (i / w + .5f) / w * 6.2832f;
                const int r = 128 + 40 * sinf(x), g = 128 + 40 * sinf(y), b = n == 3 ? 240 : 20 + level * 25;
                p[i] = 0xff000000 | r | g << 8 | b << 16;
            }
            [t[n] replaceRegion:MTLRegionMake2D(0, 0, w, w) mipmapLevel:level withBytes:p bytesPerRow:w * 4];
        }
        free(p);
    }
    static const uint16_t order[6] = {0, 1, 2, 3, 4, 5};
    id<MTLBuffer> index = [d newBufferWithBytes:order length:12 options:0], o[OPEN];
    id<MTLCommandBuffer> open[OPEN];
    for (int n = 0; n < CARDS; n++) @autoreleasepool {
        const int samples = n & 1 ? 4 : 1, depth = n >> 1 & 1, kind = n / 4 % KINDS;
        const MTLPixelFormat f = depth ? MTLPixelFormatBGRA8Unorm : MTLPixelFormatRGBA8Unorm;
        MTLRenderPipelineDescriptor *pd = [[MTLRenderPipelineDescriptor new] autorelease];
        pd.vertexFunction = [l newFunctionWithName:@"v"], pd.fragmentFunction = [l newFunctionWithName:[NSString stringWithFormat:@"f%d", kind]], pd.rasterSampleCount = samples;
        pd.colorAttachments[0].pixelFormat = f, pd.colorAttachments[0].blendingEnabled = depth;
        pd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha, pd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        if (depth) pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> p = [d newRenderPipelineStateWithDescriptor:pd error:&e];
        if (!p) return printf("no pipeline: %s\n", e.description.UTF8String), 0;
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f width:S height:S mipmapped:NO];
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
        [q setRenderPipelineState:p], [q setVertexBytes:m length:64 atIndex:0], [q setFragmentTexture:t[0] atIndex:0], [q setFragmentTexture:t[1] atIndex:1], [q setFragmentTexture:t[2] atIndex:2], [q setFragmentTexture:t[3] atIndex:3];
        if (depth) {
            MTLDepthStencilDescriptor *dd = [[MTLDepthStencilDescriptor new] autorelease];
            dd.depthCompareFunction = MTLCompareFunctionLess, dd.depthWriteEnabled = YES, [q setDepthStencilState:[d newDepthStencilStateWithDescriptor:dd]];
        }
        if (depth) {
            float back[16];
            memcpy(back, m, 64), back[14] += 1, back[15] += 1;
            [q setVertexBytes:back length:64 atIndex:0], [q drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6 indexType:MTLIndexTypeUInt16 indexBuffer:index indexBufferOffset:0];
            [q setVertexBytes:m length:64 atIndex:0], [q drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6 indexType:MTLIndexTypeUInt16 indexBuffer:index indexBufferOffset:0];
        } else [q drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [q endEncoding];
        const int at = n % OPEN;
        o[at] = [d newBufferWithLength:S * S * 4 options:MTLResourceStorageModeShared], open[at] = [b retain];
        id<MTLBlitCommandEncoder> w = [b blitCommandEncoder];
        [w copyFromTexture:one sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(S, S, 1) toBuffer:o[at] destinationOffset:0 destinationBytesPerRow:S * 4 destinationBytesPerImage:S * S * 4];
        [w endEncoding], [b commit];
        if (!depth) [b waitUntilCompleted];
        for (int i = 0; at == OPEN - 1 && i < OPEN; i++) {
            [open[i] waitUntilCompleted];
            if (open[i].status != MTLCommandBufferStatusCompleted) return printf("failed: %s\n", open[i].error.description.UTF8String), 0;
            memcpy(out + (n - at + i) * S * S, o[i].contents, S * S * 4), [o[i] release], [open[i] release];
        }
    }
    for (int n = 0; n < SCENES; n++) @autoreleasepool { if (!scene(d, n, out + (CARDS + n) * S * S)) return 0; }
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
        if (getenv("EDGES_OUT")) [[NSData dataWithBytesNoCopy:b length:bytes freeWhenDone:NO] writeToFile:@(getenv("EDGES_OUT")) atomically:NO];
    }
    int bad = 0, all = 0;
    for (int n = 0; n < PICTURES; n++) {
        const int k = n < CARDS ? n / 4 / KINDS : 1, limit = n & 1 ? 40 : 12;
        int off[2] = {0}, shown = 0;
        char first[200] = "";
        for (int i = 0; i < S * S; i++) {
            const uint32_t u = a[n * S * S + i], v = b[n * S * S + i];
            int most = 0;
            for (int c = 0; c < 32; c += 8) most = MAX(most, abs((int)(u >> c & 255) - (int)(v >> c & 255)));
            if (most <= limit) continue;
            off[n < CARDS && !cut[k][i]]++;
            if (shown < 5) shown++, snprintf(first + strlen(first), sizeof(first) - strlen(first), " (%d,%d %08x for %08x)", i % S, i / S, v, u);
        }
        all += off[0] + off[1];
        if (off[0] + off[1]) printf("%s, %s, %d samples, %s: edge %d, inside %d%s\n", n < CARDS ? poses[k] : "SceneKit", n < CARDS ? kinds[n / 4 % KINDS] : "cards", n & 1 ? 4 : 1, n < CARDS ? n & 2 ? "crowd" : "plain" : n & 2 ? "lit" : "unlit", off[0], off[1], first), bad++;
    }
    printf("edges: %d of %d pictures off, %d pixels, %s\n", bad, PICTURES, all, bad ? "FAILED" : "PASSED");
    return bad != 0;
}
