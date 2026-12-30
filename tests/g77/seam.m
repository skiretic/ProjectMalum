/* SPDX-License-Identifier: MIT */
/* A tilted quad of one color that covers the whole picture: every pixel has to have that color, those on the line between its two triangles too.
 * seam [BUNDLE]: in ten formats, with one sample and four, blended or not, with depth or not, colors from the shader, a varying and a texture;
 * then the same from SceneKit. */
#import <AppKit/AppKit.h>
#import <Metal/Metal.h>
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
enum { W = 200, H = 160 };
static const struct { const char *name; MTLPixelFormat f; int bytes; } formats[] = {
    {"rgba16f", MTLPixelFormatRGBA16Float, 8}, {"bgra8", MTLPixelFormatBGRA8Unorm, 4}, {"bgra8 srgb", MTLPixelFormatBGRA8Unorm_sRGB, 4}, {"rgb10a2", MTLPixelFormatRGB10A2Unorm, 4},
    {"rg11b10f", MTLPixelFormatRG11B10Float, 4}, {"rg16f", MTLPixelFormatRG16Float, 4}, {"r32f", MTLPixelFormatR32Float, 4}, {"rgba8", MTLPixelFormatRGBA8Unorm, 4}, {"r16f", MTLPixelFormatR16Float, 2}, {"r8", MTLPixelFormatR8Unorm, 1}};
static NSString *source = @"#include <metal_stdlib>\nusing namespace metal; struct V { float4 p [[position]]; float2 t; float4 c; };"
    "vertex V v(uint i [[vertex_id]], constant float4x4 &m [[buffer(0)]]) { const float2 a[6] = {{-1, -1}, {1, -1}, {-1, 1}, {-1, 1}, {1, -1}, {1, 1}}; V o; o.p = m * float4(a[i], 0, 1); o.t = a[i] * .5 + .5; o.c = float4(.25, .5, .75, 1); return o; }"
    "fragment float4 f0() { return float4(.25, .5, .75, 1); }"
    "fragment float4 f1(V in [[stage_in]]) { return in.c; }"
    "struct Two { float4 a [[color(0)]]; float4 b [[color(1)]]; }; fragment Two f3(V in [[stage_in]], constant float4 &c [[buffer(0)]]) { return {c, c.wzyx}; }"
    "fragment float4 f4(V in [[stage_in]], constant float4 &c [[buffer(0)]]) { return c; }"
    "kernel void k(texture2d_ms<float> m [[texture(0)]], texture2d<float> o [[texture(1)]], device float4 *p [[buffer(0)]], uint2 g [[thread_position_in_grid]]) {"
    " uint i = 3 * (g.y * m.get_width() + g.x); float4 a = m.read(g, 0), b = m.read(g, 1), c = m.read(g, 2), d = m.read(g, 3);"
    " p[i] = (a + b + c + d) * .25; p[i + 1] = o.read(g); p[i + 2] = float4(max(max(a, b), max(c, d)) - min(min(a, b), min(c, d))); }"
    "fragment half4 f2(V in [[stage_in]], texture2d<half> t [[texture(0)]]) { constexpr sampler s(filter::linear); return t.sample(s, in.t); }";
static id<MTLBuffer> back(id<MTLDevice> d, id<MTLCommandBuffer> b, id<MTLTexture> one, int bytes) {
    id<MTLBuffer> o = [d newBufferWithLength:W * H * bytes + 1024 options:MTLResourceStorageModeShared];
    id<MTLBlitCommandEncoder> w = [b blitCommandEncoder];
    [w copyFromTexture:one sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(W, H, 1) toBuffer:o destinationOffset:0 destinationBytesPerRow:W * bytes destinationBytesPerImage:W * H * bytes];
    [w endEncoding], [b commit], [b waitUntilCompleted];
    if (b.status != MTLCommandBufferStatusCompleted) printf("failed: %s\n", b.error.description.UTF8String);
    return o;
}
static int look(const char *what, const uint8_t *p, int bytes) { /* unlike the most frequent of a few pixels? */
    const uint8_t *want = p + (W * 20 + 20) * bytes;
    int off = 0;
    char text[300] = "";
    for (int i = 0; i < W * H; i++) {
        int most = 0;
        if (!memcmp(what, "r32f", 4)) most = fabsf(((const float *)p)[i] - *(const float *)want) > 1e-5f;
        else if (bytes == 8 || !memcmp(what, "r", 1)) { most = memcmp(p + i * bytes, want, bytes) != 0; }
        else for (int k = 0; k < bytes; k++) most = MAX(most, abs(p[i * bytes + k] - want[k]) > 1);
        if (most && off++ < 5) {
            snprintf(text + strlen(text), sizeof(text) - strlen(text), " (%d,%d ", i % W, i / W);
            for (int k = bytes; k--;) snprintf(text + strlen(text), sizeof(text) - strlen(text), "%02x", p[i * bytes + k]);
            strlcat(text, ")", sizeof(text));
        }
    }
    printf("%-46s %5d off, want ", what, off);
    for (int k = bytes; k--;) printf("%02x", want[k]);
    printf("%s\n", text);
    return off != 0;
}
static MTLRenderPassDescriptor *pass(id<MTLDevice> d, MTLPixelFormat f, int samples, int depth, id<MTLTexture> *one) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f width:W height:H mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, td.storageMode = MTLStorageModePrivate;
    MTLRenderPassDescriptor *q = [MTLRenderPassDescriptor renderPassDescriptor];
    *one = [d newTextureWithDescriptor:td];
    q.colorAttachments[0].texture = *one, q.colorAttachments[0].loadAction = MTLLoadActionClear, q.colorAttachments[0].storeAction = MTLStoreActionStore, q.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
    if (samples > 1) {
        td.textureType = MTLTextureType2DMultisample, td.sampleCount = samples;
        q.colorAttachments[0].texture = [d newTextureWithDescriptor:td], q.colorAttachments[0].resolveTexture = *one, q.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
    }
    if (depth) td.pixelFormat = MTLPixelFormatDepth32Float, q.depthAttachment.texture = [d newTextureWithDescriptor:td], q.depthAttachment.loadAction = MTLLoadActionClear, q.depthAttachment.clearDepth = 1;
    return q;
}
/* Triangles of very different colors over each other, 4 samples: the average the pass writes against one that a kernel makes of the samples
 * themselves. Then a second pass that loads the samples and draws more. 'how': 0 one target, 1 blended, 2 with a second target of 8 bits, 3 and of the same format. */
static int averages(id<MTLDevice> d, id<MTLCommandQueue> c, id<MTLLibrary> l, int k, int how) {
    NSError *e = nil;
    const MTLPixelFormat other = how == 2 ? MTLPixelFormatRGBA8Unorm : formats[k].f;
    MTLRenderPipelineDescriptor *r = [[[MTLRenderPipelineDescriptor alloc] init] autorelease];
    r.vertexFunction = [l newFunctionWithName:@"v"], r.fragmentFunction = [l newFunctionWithName:how > 1 ? @"f3" : @"f4"], r.rasterSampleCount = 4;
    r.colorAttachments[0].pixelFormat = formats[k].f;
    if (how == 1) r.colorAttachments[0].blendingEnabled = YES, r.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha, r.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    if (how > 1) r.colorAttachments[1].pixelFormat = other;
    id<MTLRenderPipelineState> p = [d newRenderPipelineStateWithDescriptor:r error:&e];
    id<MTLComputePipelineState> q = [d newComputePipelineStateWithFunction:[l newFunctionWithName:@"k"] error:&e];
    if (!p || !q) return printf("averages: %s\n", e.description.UTF8String), 1;
    id<MTLTexture> many[2], one[2];
    MTLRenderPassDescriptor *o = pass(d, formats[k].f, 4, 0, &one[0]);
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:formats[k].f width:W height:H mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, td.storageMode = MTLStorageModePrivate;
    for (int i = 0; i < 1 + (how > 1); i++) {
        td.pixelFormat = i ? other : formats[k].f, td.textureType = MTLTextureType2D, td.sampleCount = 1, one[i] = [d newTextureWithDescriptor:td];
        td.textureType = MTLTextureType2DMultisample, td.sampleCount = 4, many[i] = [d newTextureWithDescriptor:td];
        o.colorAttachments[i].texture = many[i], o.colorAttachments[i].resolveTexture = one[i], o.colorAttachments[i].storeAction = MTLStoreActionStoreAndMultisampleResolve, o.colorAttachments[i].clearColor = MTLClearColorMake(.125, .25, .5, 1);
    }
    int bad = 0;
    for (int part = 0; part < 2; part++) { /* cleared; loaded */
        for (int i = 0; i < 1 + (how > 1); i++) o.colorAttachments[i].loadAction = part ? MTLLoadActionLoad : MTLLoadActionClear;
        id<MTLCommandBuffer> b = [c commandBuffer];
        id<MTLRenderCommandEncoder> x = [b renderCommandEncoderWithDescriptor:o];
        [x setRenderPipelineState:p];
        for (int i = 0; i < 6; i++) {
            const float a = i * 1.1f + part * .5f, z = .55f - i * .06f, m[16] = {z * cosf(a), z * sinf(a), 0, 0, -z * sinf(a), z * cosf(a), 0, 0, 0, 0, 0, 0, .1f * i - .3f + part * .2f, .2f - .1f * i, .5f, 1};
            const float hot = k == 0 || (k >= 4 && k != 7 && k != 9) ? 6 : 1, u[4] = {i & 1 ? hot : .05f, i & 2 ? hot * .7f : .02f, i % 3 ? .3f : hot * .5f, .75f};
            [x setVertexBytes:m length:64 atIndex:0], [x setFragmentBytes:u length:16 atIndex:0];
            [x drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        }
        [x endEncoding], [b commit], [b waitUntilCompleted];
        for (int i = 0; i < 1 + (how > 1); i++) {
            id<MTLBuffer> v = [d newBufferWithLength:W * H * 48 options:MTLResourceStorageModeShared];
            b = [c commandBuffer];
            id<MTLComputeCommandEncoder> y = [b computeCommandEncoder];
            [y setComputePipelineState:q], [y setTexture:many[i] atIndex:0], [y setTexture:one[i] atIndex:1], [y setBuffer:v offset:0 atIndex:0];
            [y dispatchThreadgroups:MTLSizeMake(W / 8, H / 8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)], [y endEncoding], [b commit], [b waitUntilCompleted];
            const float *f = v.contents;
            int off = 0, edge = 0;
            float most = 0;
            for (int n = 0; n < W * H; n++) {
                float worst = 0, apart = 0;
                for (int j = 0; j < (k == 3 && !(i && how == 2) ? 3 : 4); j++) { /* not 2 bits of alpha */
                    const float want = f[12 * n + j], got = f[12 * n + 4 + j], err = isfinite(got) ? fabsf(want - got) / fmaxf(fabsf(want), .25f) : 1e9f;
                    worst = fmaxf(worst, err), apart = fmaxf(apart, f[12 * n + 8 + j]);
                }
                edge += apart > .01f, off += worst > .04f, most = fmaxf(most, worst);
            }
            printf("averages, %s, %s, %s%s: %d of %d edge pixels off, up to %.3f\n", formats[k].name, (const char *[]){"plain", "blended", "and 8 bits", "two alike"}[how], part ? "loaded" : "cleared", i ? ", the second" : "", off, edge, most);
            bad += off || !edge || b.status != MTLCommandBufferStatusCompleted;
        }
    }
    return bad;
}
/* Like a settings window that a user saw lines in: eight tilted cards over a mirroring floor, 16-bit float, 4 samples, small cards above them. Into 'file': 8-bit RGBA, 1456x800. */
static int cards(id<MTLDevice> d, id<MTLCommandQueue> c, const char *file) {
    enum { A = 1456, B = 800 };
    SCNScene *z = [SCNScene scene];
    for (int i = -4; i <= 4; i++) for (int small = 0; small < 2; small++) {
        SCNPlane *shape = [SCNPlane planeWithWidth:1.5 height:small ? .33 : 1.2];
        shape.cornerRadius = small ? .04 : .1;
        SCNNode *n = [SCNNode nodeWithGeometry:shape];
        SCNMaterial *m = shape.firstMaterial;
        m.lightingModelName = SCNLightingModelConstant, m.doubleSided = YES;
        m.diffuse.contents = [NSImage imageWithSize:NSMakeSize(200, small ? 44 : 160) flipped:NO drawingHandler:^BOOL(NSRect u) {
            [[NSColor colorWithSRGBRed:i == 4 ? 1 : .15 + .03 * (i + 4) green:i == 4 ? 1 : .14 blue:i == 4 ? 1 : .3 alpha:1] set], NSRectFill(u);
            for (int k = 0; k < 40; k++) [(k & 1 ? NSColor.systemPinkColor : NSColor.systemBlueColor) set], NSRectFill(NSMakeRect(20 + 4 * k, 10, 3, u.size.height * (.2 + .04 * (k * 7 % 5))));
            return YES; }];
        n.position = SCNVector3Make(i * .62 + (i > 0 ? .75 : i < 0 ? -.75 : 0), small ? 1.45 : .62, i ? -1 : 0), n.eulerAngles = SCNVector3Make(0, i > 0 ? -1.1 : i < 0 ? 1.1 : 0, 0);
        [z.rootNode addChildNode:n];
    }
    SCNFloor *floor = [SCNFloor floor];
    floor.reflectivity = .3, floor.reflectionFalloffEnd = 1.5, floor.firstMaterial.diffuse.contents = [NSColor colorWithWhite:.05 alpha:1], floor.firstMaterial.lightingModelName = SCNLightingModelConstant;
    [z.rootNode addChildNode:[SCNNode nodeWithGeometry:floor]];
    SCNNode *eye = [SCNNode node];
    eye.camera = [SCNCamera camera], eye.position = SCNVector3Make(0, .9, 3.4), eye.camera.wantsHDR = YES, [z.rootNode addChildNode:eye];
    z.background.contents = [NSColor colorWithWhite:.05 alpha:1];
    SCNRenderer *r = [SCNRenderer rendererWithDevice:d options:nil];
    r.scene = z, r.pointOfView = eye;
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float width:A height:B mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, td.storageMode = MTLStorageModePrivate;
    id<MTLTexture> one = [d newTextureWithDescriptor:td];
    td.textureType = MTLTextureType2DMultisample, td.sampleCount = 4;
    MTLRenderPassDescriptor *q = [MTLRenderPassDescriptor renderPassDescriptor];
    q.colorAttachments[0].texture = [d newTextureWithDescriptor:td], q.colorAttachments[0].resolveTexture = one, q.colorAttachments[0].loadAction = MTLLoadActionClear, q.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
    id<MTLCommandBuffer> b;
    for (int i = 0; i < 4; i++) { /* the first picture may come before SceneKit has all of it */
        if (i) [b commit], [b waitUntilCompleted];
        b = [c commandBuffer], [r renderAtTime:i * .1 viewport:CGRectMake(0, 0, A, B) commandBuffer:b passDescriptor:q];
        if (b.error) printf("cards: %s\n", b.error.description.UTF8String);
    }
    id<MTLBuffer> o = [d newBufferWithLength:A * B * 8 options:MTLResourceStorageModeShared];
    id<MTLBlitCommandEncoder> w = [b blitCommandEncoder];
    [w copyFromTexture:one sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(A, B, 1) toBuffer:o destinationOffset:0 destinationBytesPerRow:A * 8 destinationBytesPerImage:A * B * 8];
    [w endEncoding], [b commit], [b waitUntilCompleted];
    const __fp16 *f = o.contents;
    uint8_t *px = malloc(A * B * 4);
    for (int i = 0; i < A * B * 4; i++) { const float v = fminf(fmaxf(f[i], 0), 1); px[i] = (i & 3) == 3 ? 255 : lrintf(255 * (v <= .0031308f ? v * 12.92f : 1.055f * powf(v, 1 / 2.4f) - .055f)); }
    const BOOL ok = b.status == MTLCommandBufferStatusCompleted && [[NSData dataWithBytesNoCopy:px length:A * B * 4] writeToFile:@(file) atomically:NO];
    return printf("cards: %s\n", ok ? "drawn" : "FAILED"), !ok;
}
int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0), setenv("MALUM_G77_APP", "1", 0);
    int bad = 0;
    @autoreleasepool {
        id<MTLDevice> d = nil;
        if (argc > 1) d = [[[NSBundle bundleWithPath:@(argv[1])].principalClass alloc] initWithAcceleratorPort:host_service()];
        else d = MTLCreateSystemDefaultDevice();
        if (!d) return printf("no device\n"), 2;
        printf("%s\n", d.name.UTF8String);
        NSError *e = nil;
        id<MTLLibrary> l = [d newLibraryWithSource:source options:nil error:&e];
        if (!l) return printf("%s\n", e.description.UTF8String), 2;
        id<MTLCommandQueue> c = [d newCommandQueue];
        const float y = .5f, f = 9, n = .5f, far = 10; /* turned about y, 3 away, larger than the picture */
        const float m[16] = {f * cosf(y), .3f, sinf(y) * far / (far - n) * .5f, sinf(y) * .5f, .2f, f, 0, 0, 0, 0, 0, 0, 0, 0, 3 * far / (far - n) - n * far / (far - n), 3};
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:64 height:64 mipmapped:NO];
        if (getenv("CARDS_ONLY")) return cards(d, c, getenv("CARDS_ONLY"));
        id<MTLTexture> t = [d newTextureWithDescriptor:td];
        static uint32_t px[64 * 64];
        for (int i = 0; i < 64 * 64; i++) px[i] = 0xffc08040;
        [t replaceRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0 withBytes:px bytesPerRow:256];
        for (int k = 0; k < 10; k++) for (int s = 1; s <= (k == 6 ? 1 : 4); s += 3) for (int w = 0; w < 5; w++) { /* w: three sources, blended, with depth */
            @autoreleasepool {
                MTLRenderPipelineDescriptor *r = [[[MTLRenderPipelineDescriptor alloc] init] autorelease];
                r.vertexFunction = [l newFunctionWithName:@"v"], r.fragmentFunction = [l newFunctionWithName:@[@"f0", @"f1", @"f2", @"f1", @"f1"][w]];
                r.colorAttachments[0].pixelFormat = formats[k].f, r.rasterSampleCount = s;
                if (w == 3) r.colorAttachments[0].blendingEnabled = YES, r.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne, r.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
                if (w == 4) r.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
                id<MTLRenderPipelineState> p = [d newRenderPipelineStateWithDescriptor:r error:&e];
                char name[80];
                snprintf(name, sizeof(name), "%s, %d samples, %s", formats[k].name, s, (const char *[]){"constant", "varying", "texture", "blended", "depth"}[w]);
                if (!p) { printf("%s: %s\n", name, e.description.UTF8String), bad++; continue; }
                id<MTLTexture> one;
                MTLRenderPassDescriptor *q = pass(d, formats[k].f, s, w == 4, &one);
                id<MTLCommandBuffer> b = [c commandBuffer];
                id<MTLRenderCommandEncoder> x = [b renderCommandEncoderWithDescriptor:q];
                [x setRenderPipelineState:p], [x setVertexBytes:m length:64 atIndex:0], [x setFragmentTexture:t atIndex:0];
                if (w == 4) { MTLDepthStencilDescriptor *z = [[[MTLDepthStencilDescriptor alloc] init] autorelease]; z.depthCompareFunction = MTLCompareFunctionLess, z.depthWriteEnabled = YES; [x setDepthStencilState:[d newDepthStencilStateWithDescriptor:z]]; }
                [x drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6], [x endEncoding];
                bad += look(name, back(d, b, one, formats[k].bytes).contents, formats[k].bytes);
            }
        }
        for (int k = 0; k < 10; k++) for (int how = 0; how < 4 && k != 6; how++) @autoreleasepool { bad += averages(d, c, l, k, how); }
        for (int k = 0; k < 3; k++) for (int s = 1; s <= 4; s += 3) for (int w = 0; w < 4; w++) { /* a flat picture on a tilted card; 1: half clear; 2: HDR camera */
            SCNScene *z = [SCNScene scene];
            SCNNode *card = [SCNNode nodeWithGeometry:[SCNPlane planeWithWidth:40 height:30]], *eye = [SCNNode node];
            SCNMaterial *q = card.geometry.firstMaterial;
            q.lightingModelName = SCNLightingModelConstant, q.doubleSided = YES;
            q.diffuse.contents = w == 3 ? (id)[NSColor colorWithSRGBRed:.149 green:.137 blue:.298 alpha:1] : [NSImage imageWithSize:NSMakeSize(64, 64) flipped:NO drawingHandler:^BOOL(NSRect u) { [[NSColor colorWithSRGBRed:.149 green:.137 blue:.298 alpha:1] set]; NSRectFill(u); return YES; }];
            if (w == 1) card.opacity = .5;
            card.eulerAngles = SCNVector3Make(0, .5, 0), eye.camera = [SCNCamera camera], eye.position = SCNVector3Make(0, .2, 3), eye.camera.wantsHDR = w == 2;
            z.background.contents = NSColor.blackColor, [z.rootNode addChildNode:card], [z.rootNode addChildNode:eye];
            SCNRenderer *r = [SCNRenderer rendererWithDevice:d options:nil];
            r.scene = z, r.pointOfView = eye;
            id<MTLTexture> one;
            MTLRenderPassDescriptor *o = pass(d, formats[k].f, s, 0, &one);
            id<MTLCommandBuffer> b = [c commandBuffer];
            [r renderAtTime:0 viewport:CGRectMake(0, 0, W, H) commandBuffer:b passDescriptor:o];
            char name[80];
            snprintf(name, sizeof(name), "SceneKit %s, %d samples, %s", formats[k].name, s, (const char *[]){"picture", "half clear", "HDR", "color"}[w]);
            bad += look(name, back(d, b, one, formats[k].bytes).contents, formats[k].bytes);
        }
        if (getenv("CARDS")) bad += cards(d, c, getenv("CARDS"));
    }
    printf("seam: %d pictures off, %s\n", bad, bad ? "FAILED" : "PASSED");
    return bad != 0;
}
