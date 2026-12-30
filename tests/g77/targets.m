/* SPDX-License-Identifier: MIT */
/* Eight colour attachments, written, loaded and blended, with one sample and with four, and a scene of SceneKit, on this Mac's GPU and
 * on ours: targets PLUGIN.bundle
 * And six in the formats of a renderer, with gaps between them. */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <SceneKit/SceneKit.h>
#include <mach/mach.h>
mach_port_t host_service(void);
@interface NSObject (Plugin)
- (id)initWithAcceleratorPort:(mach_port_t)port;
@end
enum { W = 100, H = 70, S = 256 };
static int run(id<MTLDevice> d, int samples, uint32_t *out) {
    NSError *e = nil;
    id<MTLLibrary> l = [d newLibraryWithSource:@"#include <metal_stdlib>\nusing namespace metal; struct V { float4 p [[position]]; float4 c; };"
        "struct O { float4 a [[color(0)]], b [[color(1)]], c [[color(2)]], d [[color(3)]], e [[color(4)]], f [[color(5)]], g [[color(6)]], h [[color(7)]]; };"
        "vertex V v(uint i [[vertex_id]], constant float4 *a [[buffer(0)]]) { return {a[2 * i], a[2 * i + 1]}; }"
        "fragment O f(V in [[stage_in]]) { float4 c = in.c; return {c, c.yzxw, c.zxyw, 1 - c, c * .5, c.yzxw * .5, c.zxyw * .5, c * .25 + .5}; }" options:nil error:&e];
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction = [l newFunctionWithName:@"v"], pd.fragmentFunction = [l newFunctionWithName:@"f"], pd.rasterSampleCount = samples;
    MTLRenderPassDescriptor *r[2] = {[MTLRenderPassDescriptor renderPassDescriptor], [MTLRenderPassDescriptor renderPassDescriptor]};
    id<MTLTexture> t[8];
    for (int i = 0; i < 8; i++) {
        pd.colorAttachments[i].pixelFormat = MTLPixelFormatBGRA8Unorm, pd.colorAttachments[i].blendingEnabled = i & 1;
        pd.colorAttachments[i].sourceRGBBlendFactor = pd.colorAttachments[i].destinationRGBBlendFactor = MTLBlendFactorOne;
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:W height:H mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget, td.storageMode = MTLStorageModePrivate, t[i] = [d newTextureWithDescriptor:td];
        if (samples > 1) td.textureType = MTLTextureType2DMultisample, td.sampleCount = samples;
        id<MTLTexture> m = samples > 1 ? [d newTextureWithDescriptor:td] : t[i];
        for (int n = 0; n < 2; n++) {
            MTLRenderPassColorAttachmentDescriptor *a = r[n].colorAttachments[i];
            a.texture = m, a.loadAction = n ? MTLLoadActionLoad : MTLLoadActionClear, a.clearColor = MTLClearColorMake(i / 14., 0, .25, 1), a.storeAction = MTLStoreActionStore;
            if (n && samples > 1) a.resolveTexture = t[i], a.storeAction = MTLStoreActionMultisampleResolve;
        }
    }
    id<MTLRenderPipelineState> p = [d newRenderPipelineStateWithDescriptor:pd error:&e];
    if (!p) return printf("no pipeline: %s\n", e.description.UTF8String), 0;
    id<MTLCommandBuffer> b = [[d newCommandQueue] commandBuffer];
    for (int n = 0; n < 2; n++) {
        const float v[2][24] = {{-1, -1, 0, 1, 1, 0, 0, 1, 1, -1, 0, 1, 0, 1, 0, 1, 0, 1, 0, 1, 0, 0, 1, 1}, {-1, .9f, 0, 1, .5f, .25f, 0, 1, 1, .9f, 0, 1, 0, .5f, .25f, 1, 0, -1, 0, 1, .25f, 0, .5f, 1}};
        id<MTLRenderCommandEncoder> q = [b renderCommandEncoderWithDescriptor:r[n]];
        [q setRenderPipelineState:p], [q setVertexBytes:v[n] length:96 atIndex:0], [q drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3], [q endEncoding];
    }
    id<MTLBuffer> o = [d newBufferWithLength:512 * H * 8 options:MTLResourceStorageModeShared];
    id<MTLBlitCommandEncoder> q = [b blitCommandEncoder];
    for (int i = 0; i < 8; i++)
        [q copyFromTexture:t[i] sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(W, H, 1) toBuffer:o destinationOffset:512 * H * i destinationBytesPerRow:512 destinationBytesPerImage:512 * H];
    [q endEncoding], [b commit], [b waitUntilCompleted];
    if (b.status != MTLCommandBufferStatusCompleted) return printf("failed: %s\n", b.error.description.UTF8String), 0;
    for (int y = 0; y < H * 8; y++) memcpy(out + y * W, (char *)o.contents + 512 * y, W * 4);
    return 1;
}
/* Up to six attachments of 728x400 in the formats of a renderer, those in 'there' only: a pass may leave some out, also the first. Drawn, loaded and
 * drawn on; 'wide': the last one is larger than the others. Compared as 8-bit pictures, each made of its attachment by a second pass. */
enum { W6 = 728, H6 = 400 };
static int six(id<MTLDevice> d, unsigned there, int wide, int samples, uint32_t *out) {
    static const MTLPixelFormat f[6] = {MTLPixelFormatRGBA16Float, MTLPixelFormatBGRA8Unorm, MTLPixelFormatRG16Float, MTLPixelFormatRGB10A2Unorm, MTLPixelFormatR16Float, MTLPixelFormatRGBA8Unorm_sRGB};
    NSError *e = nil;
    id<MTLLibrary> l = [d newLibraryWithSource:@"#include <metal_stdlib>\nusing namespace metal; struct V { float4 p [[position]]; float4 c; };"
        "struct O { float4 a [[color(0)]], b [[color(1)]]; float2 c [[color(2)]]; float4 d [[color(3)]]; float e [[color(4)]]; float4 f [[color(5)]]; };"
        "vertex V v(uint i [[vertex_id]], constant float4 *a [[buffer(0)]]) { return {a[2 * i], a[2 * i + 1]}; }"
        "fragment O f(V in [[stage_in]]) { float4 c = in.c; return {c, c.yzxw, c.zx, 1 - c * .5, c.y, c.zxyw * .5}; }"
        "fragment float4 g(V in [[stage_in]], texture2d<float> t [[texture(0)]]) { return t.read(uint2(in.p.xy)); }" options:nil error:&e];
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new], *cd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction = cd.vertexFunction = [l newFunctionWithName:@"v"], pd.fragmentFunction = [l newFunctionWithName:@"f"], cd.fragmentFunction = [l newFunctionWithName:@"g"], pd.rasterSampleCount = samples;
    cd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    MTLRenderPassDescriptor *r[2] = {[MTLRenderPassDescriptor renderPassDescriptor], [MTLRenderPassDescriptor renderPassDescriptor]};
    id<MTLTexture> t[6] = {nil};
    for (int i = 0; i < 6; i++) {
        if (!(there >> i & 1)) continue;
        pd.colorAttachments[i].pixelFormat = f[i];
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f[i] width:W6 + (wide && i == 5) * 72 height:H6 + (wide && i == 5) * 40 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, td.storageMode = MTLStorageModePrivate, t[i] = [d newTextureWithDescriptor:td];
        if (samples > 1) td.textureType = MTLTextureType2DMultisample, td.sampleCount = samples;
        id<MTLTexture> m = samples > 1 ? [d newTextureWithDescriptor:td] : t[i];
        for (int n = 0; n < 2; n++) {
            MTLRenderPassColorAttachmentDescriptor *a = r[n].colorAttachments[i];
            a.texture = m, a.loadAction = n ? MTLLoadActionLoad : MTLLoadActionClear, a.clearColor = MTLClearColorMake(i / 10., .5, .25, 1), a.storeAction = MTLStoreActionStore;
            if (n && samples > 1) a.resolveTexture = t[i], a.storeAction = MTLStoreActionMultisampleResolve;
        }
    }
    id<MTLRenderPipelineState> p = [d newRenderPipelineStateWithDescriptor:pd error:&e], c = [d newRenderPipelineStateWithDescriptor:cd error:&e];
    if (!p || !c) return printf("no pipeline: %s\n", e.description.UTF8String), 0;
    id<MTLCommandBuffer> b = [[d newCommandQueue] commandBuffer];
    for (int n = 0; n < 2; n++) {
        const float v[2][24] = {{-1, -1, 0, 1, 1, 0, 0, 1, 1, -1, 0, 1, 0, 1, 0, 1, 0, 1, 0, 1, 0, 0, 1, 1}, {-1, .9f, 0, 1, .5f, .25f, 0, 1, 1, .9f, 0, 1, 0, .5f, .25f, 1, 0, -1, 0, 1, .25f, 0, .5f, 1}};
        id<MTLRenderCommandEncoder> q = [b renderCommandEncoderWithDescriptor:r[n]];
        [q setRenderPipelineState:p], [q setVertexBytes:v[n] length:96 atIndex:0], [q drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3], [q endEncoding];
    }
    id<MTLBuffer> o = [d newBufferWithLength:3072 * H6 * 6 options:MTLResourceStorageModeShared];
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:W6 height:H6 mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget, td.storageMode = MTLStorageModePrivate;
    for (int i = 0; i < 6; i++) {
        if (!t[i]) continue;
        static const float all[24] = {-1, -1, 0, 1, 0, 0, 0, 0, 3, -1, 0, 1, 0, 0, 0, 0, -1, 3, 0, 1, 0, 0, 0, 0};
        MTLRenderPassDescriptor *one = [MTLRenderPassDescriptor renderPassDescriptor];
        one.colorAttachments[0].texture = [d newTextureWithDescriptor:td], one.colorAttachments[0].loadAction = MTLLoadActionClear, one.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> q = [b renderCommandEncoderWithDescriptor:one];
        [q setRenderPipelineState:c], [q setVertexBytes:all length:96 atIndex:0], [q setFragmentTexture:t[i] atIndex:0], [q drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3], [q endEncoding];
        id<MTLBlitCommandEncoder> w = [b blitCommandEncoder];
        [w copyFromTexture:one.colorAttachments[0].texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(W6, H6, 1) toBuffer:o destinationOffset:3072 * H6 * i destinationBytesPerRow:3072 destinationBytesPerImage:3072 * H6];
        [w endEncoding];
    }
    [b commit], [b waitUntilCompleted];
    if (b.status != MTLCommandBufferStatusCompleted) return printf("failed: %s\n", b.error.description.UTF8String), 0;
    for (int y = 0; y < H6 * 6; y++) memcpy(out + y * W6, (char *)o.contents + 3072 * y, W6 * 4);
    return 1;
}
/* 30 attributes from 30 buffers: one per vertex, the others per instance in steps of 1 to 4, or constant; instances from 5 on */
static int attributes(id<MTLDevice> d, uint32_t *out) {
    NSError *e = nil;
    NSMutableString *t = [NSMutableString stringWithString:@"#include <metal_stdlib>\nusing namespace metal; struct V { float4 p [[position]]; float4 c; }; struct A { float2 p [[attribute(0)]];"], *sum = [NSMutableString string];
    for (int i = 1; i < 30; i++) [t appendFormat:@"float a%d [[attribute(%d)]];", i, i], [sum appendFormat:@"c = fract(c * 1.1 + float4(a.a%d, a.a%d * .5, a.a%d * .3, 0));", i, i, i];
    [t appendFormat:@"}; vertex V v(A a [[stage_in]], uint i [[instance_id]]) { float4 c = 0; %@ i -= 5; return {float4(a.p * .1 + float2(i %% 8, i / 8) * .25 - .875, 0, 1), c}; } fragment float4 f(V in [[stage_in]]) { return float4(in.c.xyz, 1); }", sum];
    id<MTLLibrary> l = [d newLibraryWithSource:t options:nil error:&e];
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction = [l newFunctionWithName:@"v"], pd.fragmentFunction = [l newFunctionWithName:@"f"], pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
    for (int i = 0; i < 30; i++) {
        vd.attributes[i].format = i ? MTLVertexFormatFloat : MTLVertexFormatFloat2, vd.attributes[i].bufferIndex = i, vd.layouts[i].stride = 8;
        vd.layouts[i].stepFunction = !i ? MTLVertexStepFunctionPerVertex : i % 5 ? MTLVertexStepFunctionPerInstance : MTLVertexStepFunctionConstant, vd.layouts[i].stepRate = i ? i % 5 : 1;
    }
    pd.vertexDescriptor = vd;
    id<MTLRenderPipelineState> p = [d newRenderPipelineStateWithDescriptor:pd error:&e];
    if (!p) return printf("no pipeline: %s\n", e.description.UTF8String), 0;
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:256 height:256 mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget, td.storageMode = MTLStorageModePrivate;
    MTLRenderPassDescriptor *r = [MTLRenderPassDescriptor renderPassDescriptor];
    r.colorAttachments[0].texture = [d newTextureWithDescriptor:td], r.colorAttachments[0].loadAction = MTLLoadActionClear, r.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLCommandBuffer> b = [[d newCommandQueue] commandBuffer];
    id<MTLRenderCommandEncoder> q = [b renderCommandEncoderWithDescriptor:r];
    [q setRenderPipelineState:p];
    for (int i = 0; i < 30; i++) {
        float v[160] = {-1, -1, 1, -1, 0, 1};
        for (int k = 0; i && k < 160; k++) v[k] = (k * 7 + i * 3) % 17 / 17.f;
        [q setVertexBuffer:[d newBufferWithBytes:v length:640 options:MTLResourceStorageModeShared] offset:0 atIndex:i];
    }
    [q drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:64 baseInstance:5], [q endEncoding];
    id<MTLBuffer> o = [d newBufferWithLength:256 * 1024 options:MTLResourceStorageModeShared];
    id<MTLBlitCommandEncoder> w = [b blitCommandEncoder];
    [w copyFromTexture:r.colorAttachments[0].texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(256, 256, 1) toBuffer:o destinationOffset:0 destinationBytesPerRow:1024 destinationBytesPerImage:256 * 1024];
    [w endEncoding], [b commit], [b waitUntilCompleted];
    if (b.status != MTLCommandBufferStatusCompleted) return printf("failed: %s\n", b.error.description.UTF8String), 0;
    return memcpy(out, o.contents, 256 * 1024), 1;
}
/* samples that pass: all; behind; half behind; dropped by the shader; without depth; none drawn; twice in one place; dropped and in front */
static int counts(id<MTLDevice> d, uint64_t *out) {
    NSError *e = nil;
    id<MTLLibrary> l = [d newLibraryWithSource:@"#include <metal_stdlib>\nusing namespace metal; struct V { float4 p [[position]]; }; vertex V v(uint i [[vertex_id]], constant float4 &r [[buffer(0)]], constant float &z [[buffer(1)]]) { return {float4(mix(r.xy, r.zw, float2(i & 1, i >> 1)), z, 1)}; }"
        "fragment float4 f(V in [[stage_in]]) { return float4(1); } fragment float4 g(V in [[stage_in]]) { if (int(in.p.x) % 3 == 0) discard_fragment(); return float4(.5); }" options:nil error:&e];
    for (int samples = 1; samples < 5; samples += 3) {
        id<MTLRenderPipelineState> p[2];
        for (int i = 0; i < 2; i++) {
            MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
            pd.vertexFunction = [l newFunctionWithName:@"v"], pd.fragmentFunction = [l newFunctionWithName:i ? @"g" : @"f"], pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
            pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float, pd.rasterSampleCount = samples;
            if (!(p[i] = [d newRenderPipelineStateWithDescriptor:pd error:&e])) return printf("no pipeline: %s\n", e.description.UTF8String), 0;
        }
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:300 height:200 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget, td.storageMode = MTLStorageModePrivate, td.sampleCount = samples, td.textureType = samples > 1 ? MTLTextureType2DMultisample : MTLTextureType2D;
        MTLRenderPassDescriptor *r = [MTLRenderPassDescriptor renderPassDescriptor];
        r.colorAttachments[0].texture = [d newTextureWithDescriptor:td], r.colorAttachments[0].loadAction = MTLLoadActionClear, r.colorAttachments[0].storeAction = MTLStoreActionStore;
        td.pixelFormat = MTLPixelFormatDepth32Float;
        r.depthAttachment.texture = [d newTextureWithDescriptor:td], r.depthAttachment.loadAction = MTLLoadActionClear, r.depthAttachment.clearDepth = 1;
        id<MTLBuffer> seen = r.visibilityResultBuffer = [d newBufferWithLength:64 options:MTLResourceStorageModeShared];
        MTLDepthStencilDescriptor *sd = [MTLDepthStencilDescriptor new];
        id<MTLDepthStencilState> always = [d newDepthStencilStateWithDescriptor:sd];
        sd.depthCompareFunction = MTLCompareFunctionLess, sd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> less = [d newDepthStencilStateWithDescriptor:sd];
        id<MTLCommandBuffer> b = [[d newCommandQueue] commandBuffer];
        id<MTLRenderCommandEncoder> q = [b renderCommandEncoderWithDescriptor:r];
        static const struct { float r[4], z; int shader, depth, times; } draw[8] = {{{-1, -1, 1, 1}, .5, 0, 1, 1}, {{-1, -1, 1, 1}, .7, 0, 1, 1}, {{-.5, -.5, .5, .5}, .3, 0, 1, 1}, {{-1, -1, 1, 1}, .4, 1, 1, 1},
            {{-.9, -.9, .1, .2}, .9, 1, 0, 1}, {{-1, -1, 1, 1}, .1, 0, 1, 0}, {{-.8, -.8, .8, .8}, .9, 0, 0, 2}, {{-.7, -.3, .77, .61}, .2, 1, 1, 1}};
        for (int i = 0; i < 8; i++) {
            [q setRenderPipelineState:p[draw[i].shader]], [q setDepthStencilState:draw[i].depth ? less : always], [q setVisibilityResultMode:MTLVisibilityResultModeCounting offset:8 * i];
            [q setVertexBytes:draw[i].r length:16 atIndex:0], [q setVertexBytes:&draw[i].z length:4 atIndex:1];
            for (int k = 0; k < draw[i].times; k++) [q drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        }
        [q endEncoding], [b commit], [b waitUntilCompleted];
        if (b.status != MTLCommandBufferStatusCompleted) return printf("failed: %s\n", b.error.description.UTF8String), 0;
        for (int i = 0; i < 8; i++) out[i] = (samples > 1 ? out[i] * 1000000 : 0) + ((uint64_t *)seen.contents)[i];
    }
    return 1;
}
/* Every kind of target: cleared and drawn, then loaded in a second pass, where a part is blended or, for whole numbers, replaced. */
static const struct kind { const char *name; MTLPixelFormat f; char type; int bytes, bits; } kinds[] = { /* bits of a component; 11: packed */
    {"R32F", MTLPixelFormatR32Float, 'f', 4, 32}, {"RG32F", MTLPixelFormatRG32Float, 'f', 8, 32}, {"RGBA32F", MTLPixelFormatRGBA32Float, 'f', 16, 32}, {"RG11B10F", MTLPixelFormatRG11B10Float, 'f', 4, 11},
    {"R16", MTLPixelFormatR16Unorm, 'f', 2, 16}, {"RG16", MTLPixelFormatRG16Unorm, 'f', 4, 16}, {"RGBA16", MTLPixelFormatRGBA16Unorm, 'f', 8, 16}, {"RGBA16 signed", MTLPixelFormatRGBA16Snorm, 'f', 8, 16},
    {"R8 signed", MTLPixelFormatR8Snorm, 'f', 1, 8}, {"RGBA8 signed", MTLPixelFormatRGBA8Snorm, 'f', 4, 8}, {"RGBA16F", MTLPixelFormatRGBA16Float, 'f', 8, 16},
    {"R8I", MTLPixelFormatR8Sint, 'i', 1, 8}, {"RGBA8UI", MTLPixelFormatRGBA8Uint, 'u', 4, 8}, {"RGBA8I", MTLPixelFormatRGBA8Sint, 'i', 4, 8}, {"R16UI", MTLPixelFormatR16Uint, 'u', 2, 16}, {"RGBA16I", MTLPixelFormatRGBA16Sint, 'i', 8, 16},
    {"RGB10A2UI", MTLPixelFormatRGB10A2Uint, 'u', 4, 10}, {"RG32UI", MTLPixelFormatRG32Uint, 'u', 8, 32}, {"RGBA32I", MTLPixelFormatRGBA32Sint, 'i', 16, 32}, {"RGBA32UI", MTLPixelFormatRGBA32Uint, 'u', 16, 32}};
static int target(id<MTLDevice> d, const struct kind *k, uint8_t *out) {
    NSError *e = nil;
    const char *type = k->type == 'f' ? "float4" : k->type == 'i' ? "int4" : "uint4";
    NSString *t = [NSString stringWithFormat:@"#include <metal_stdlib>\nusing namespace metal; struct V { float4 p [[position]]; float2 t; }; vertex V v(uint i [[vertex_id]], constant float4 &r [[buffer(0)]]) { float2 t = float2(i & 1, i >> 1); return {float4(mix(r.xy, r.zw, t), 0, 1), t}; }"
        "fragment %s f(V in [[stage_in]]) { float4 c = float4(in.t, in.t.x * in.t.y, .25 + in.t.x * .5); return %s(%s); }", type, type, k->type == 'f' ? "c" : k->type == 'i' ? "(c - .5) * 200" : "c * 100"];
    id<MTLLibrary> l = [d newLibraryWithSource:t options:nil error:&e];
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:k->f width:64 height:64 mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget, td.storageMode = MTLStorageModePrivate;
    MTLRenderPassDescriptor *r = [MTLRenderPassDescriptor renderPassDescriptor];
    r.colorAttachments[0].texture = [d newTextureWithDescriptor:td], r.colorAttachments[0].storeAction = MTLStoreActionStore;
    r.colorAttachments[0].clearColor = k->type == 'f' ? MTLClearColorMake(.2, .7, .4, .6) : MTLClearColorMake(3, 77, 5, 2);
    id<MTLCommandBuffer> b = [[d newCommandQueue] commandBuffer];
    for (int i = 0; i < 2; i++) {
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [l newFunctionWithName:@"v"], pd.fragmentFunction = [l newFunctionWithName:@"f"], pd.colorAttachments[0].pixelFormat = k->f;
        if (i && k->type == 'f') {
            MTLRenderPipelineColorAttachmentDescriptor *c = pd.colorAttachments[0];
            c.blendingEnabled = YES, c.sourceRGBBlendFactor = MTLBlendFactorSourceAlpha, c.destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha, c.sourceAlphaBlendFactor = MTLBlendFactorOne, c.destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
            c.writeMask = MTLColorWriteMaskAll & ~MTLColorWriteMaskGreen;
        }
        id<MTLRenderPipelineState> p = [d newRenderPipelineStateWithDescriptor:pd error:&e];
        if (!p) return printf("%s: no pipeline: %s\n", k->name, e.description.UTF8String), 0;
        r.colorAttachments[0].loadAction = i ? MTLLoadActionLoad : MTLLoadActionClear;
        id<MTLRenderCommandEncoder> q = [b renderCommandEncoderWithDescriptor:r];
        static const float where[2][4] = {{-.75, -.75, .5, .75}, {-.25, -.5, 1, 1}};
        [q setRenderPipelineState:p], [q setVertexBytes:where[i] length:16 atIndex:0], [q drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4], [q endEncoding];
    }
    id<MTLBuffer> o = [d newBufferWithLength:64 * 1024 options:MTLResourceStorageModeShared];
    id<MTLBlitCommandEncoder> w = [b blitCommandEncoder];
    [w copyFromTexture:r.colorAttachments[0].texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(64, 64, 1) toBuffer:o destinationOffset:0 destinationBytesPerRow:1024 destinationBytesPerImage:64 * 1024];
    [w endEncoding], [b commit], [b waitUntilCompleted];
    if (b.status != MTLCommandBufferStatusCompleted) return printf("%s: failed: %s\n", k->name, b.error.description.UTF8String), 0;
    return memcpy(out, o.contents, 64 * 1024), 1;
}
static int target_kinds(id<MTLDevice> apple, id<MTLDevice> ours) {
    static uint8_t a[65536], b[65536];
    int bad = 0;
    for (unsigned i = 0; i < sizeof(kinds) / sizeof(kinds[0]); i++) {
        const struct kind *k = &kinds[i];
        int w = 0;
        double most = 0;
        const int ok = target(apple, k, a) && target(ours, k, b);
        for (int y = 0; ok && y < 64; y++) for (int x = 0; x < 64 * k->bytes; x += k->bits == 8 ? 1 : k->bits == 16 ? 2 : 4) {
            const uint8_t *p = a + 1024 * y + x, *q = b + 1024 * y + x;
            double n = 0;
            if (k->bits == 8) n = abs((int8_t)(*p - *q));
            else if (k->bits == 16) n = abs((int16_t)(*(uint16_t *)p - *(uint16_t *)q));
            else if (k->bits == 32 && k->type == 'f') n = fabs(*(float *)p - *(float *)q) * 1e5;
            else if (k->bits == 32) n = llabs((long long)*(int *)p - *(int *)q);
            else for (int c = 0, u = *(uint32_t *)p, v = *(uint32_t *)q; c < 3; c++) n = fmax(n, abs((int)((uint32_t)u >> (k->bits * c) & 1023) - (int)((uint32_t)v >> (k->bits * c) & 1023)));
            w += n > (k->type == 'f' ? 2 : 0), most = fmax(most, n);
        }
        printf("target %s: %d values differ, at most %g, %s\n", k->name, w, most, ok && !w ? "PASSED" : "FAILED"), bad += !ok || w;
    }
    return bad;
}
static int scene(id<MTLDevice> d, uint32_t *out) {
    SCNScene *s = [SCNScene scene];
    s.background.contents = [NSColor colorWithSRGBRed:.1 green:.2 blue:.3 alpha:1];
    SCNNode *box = [SCNNode nodeWithGeometry:[SCNBox boxWithWidth:2 height:1.4 length:.4 chamferRadius:.1]], *eye = [SCNNode node], *lamp = [SCNNode node];
    box.geometry.firstMaterial.diffuse.contents = [NSColor colorWithSRGBRed:.9 green:.4 blue:.1 alpha:1], box.eulerAngles = SCNVector3Make(.4, .6, 0);
    eye.camera = [SCNCamera camera], eye.position = SCNVector3Make(0, 0, 4), lamp.light = [SCNLight light], lamp.light.type = SCNLightTypeOmni, lamp.position = SCNVector3Make(3, 4, 6);
    if (getenv("AO")) eye.camera.screenSpaceAmbientOcclusionIntensity = 1, eye.camera.screenSpaceAmbientOcclusionRadius = 1;
    for (SCNNode *n in @[box, eye, lamp]) [s.rootNode addChildNode:n];
    SCNRenderer *r = [SCNRenderer rendererWithDevice:d options:nil];
    r.scene = s, r.pointOfView = eye;
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:S height:S mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, td.storageMode = MTLStorageModePrivate;
    MTLRenderPassDescriptor *p = [MTLRenderPassDescriptor renderPassDescriptor];
    p.colorAttachments[0].texture = [d newTextureWithDescriptor:td], p.colorAttachments[0].loadAction = MTLLoadActionClear, p.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLCommandBuffer> b = [[d newCommandQueue] commandBuffer];
    [r renderAtTime:0 viewport:CGRectMake(0, 0, S, S) commandBuffer:b passDescriptor:p];
    id<MTLBuffer> o = [d newBufferWithLength:S * S * 4 options:MTLResourceStorageModeShared];
    id<MTLBlitCommandEncoder> q = [b blitCommandEncoder];
    [q copyFromTexture:p.colorAttachments[0].texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(S, S, 1) toBuffer:o destinationOffset:0 destinationBytesPerRow:S * 4 destinationBytesPerImage:S * S * 4];
    [q endEncoding], [b commit], [b waitUntilCompleted];
    if (b.status != MTLCommandBufferStatusCompleted) return printf("failed: %s\n", b.error.description.UTF8String), 0;
    memcpy(out, o.contents, S * S * 4);
    return 1;
}
static int differ(const uint32_t *a, const uint32_t *b, int n, int by) {
    int bad = 0;
    for (int i = 0; i < n * 4; i++) bad += abs(((uint8_t *)a)[i] - ((uint8_t *)b)[i]) > by;
    return bad;
}
int main(int argc, char **argv) {
    static uint32_t a[2][W * H * 8], s[2][S * S];
    int bad = 0;
    setvbuf(stdout, NULL, _IOLBF, 0), setenv("MALUM_G77_APP", "1", 0);
    @autoreleasepool {
        NSBundle *b = [NSBundle bundleWithPath:@(argc > 1 ? argv[1] : "")];
        id<MTLDevice> ours = [b load] ? [[b.principalClass alloc] initWithAcceleratorPort:host_service()] : nil, apple = MTLCreateSystemDefaultDevice();
        if (!ours) return printf("no plug-in\n"), 2;
        for (int n = 1; n <= 4; n += 3) {
            const int ok = run(apple, n, a[0]) && run(ours, n, a[1]);
            for (int i = 0; i < 8 && ok; i++) {
                const int w = differ(a[0] + i * W * H, a[1] + i * W * H, W * H, n > 1 ? 40 : 2);
                if (w) printf("attachment %d, %d samples: %d values differ\n", i, n, w), bad++;
            }
            bad += !ok;
        }
        printf("eight attachments: %s\n", bad ? "FAILED" : "PASSED");
        static uint32_t x[2][W6 * H6 * 6];
        static const struct { unsigned there; int wide, samples; const char *name; } sets[] = {{0x3f, 0, 1, "all"}, {0x23, 0, 1, "0, 1 and 5"}, {0x3e, 0, 1, "all but 0"}, {0x20, 0, 1, "5 alone"}, {0x3f, 1, 1, "all, 5 larger"}, {0x23, 0, 4, "0, 1 and 5, 4 samples"}};
        for (unsigned k = 0; k < sizeof(sets) / sizeof(sets[0]); k++) {
            memset(x, 0, sizeof(x));
            const int ok = six(apple, sets[k].there, sets[k].wide, sets[k].samples, x[0]) && six(ours, sets[k].there, sets[k].wide, sets[k].samples, x[1]), w = differ(x[0], x[1], W6 * H6 * 6, sets[k].samples > 1 ? 40 : 3);
            printf("728x400, six attachments, %s: %d values differ, %s\n", sets[k].name, w, ok && w < 400 ? "PASSED" : "FAILED"), bad += !ok || w >= 400;
        }
        {
            const int ok = attributes(apple, x[0]) && attributes(ours, x[1]), w = differ(x[0], x[1], 65536, 3);
            printf("30 attributes from 30 buffers, instances from 5 on: %d values differ, %s\n", w, ok && w < 100 ? "PASSED" : "FAILED"), bad += !ok || w >= 100;
        }
        {
            uint64_t n[2][8];
            const int ok = counts(apple, n[0]) && counts(ours, n[1]);
            int w = 0;
            for (int i = 0; ok && i < 8; i++) w += llabs((long long)(n[0][i] - n[1][i])), printf("samples counted, %d: %llu, %llu\n", i, n[0][i], n[1][i]);
            printf("samples counted: %s\n", ok && !w ? "PASSED" : "FAILED"), bad += !ok || w;
        }
        bad += target_kinds(apple, ours);
        if (scene(apple, s[0]) && scene(ours, s[1])) printf("SceneKit: %d values off by more than 4, %d by more than 32\n", differ(s[0], s[1], S * S, 4), differ(s[0], s[1], S * S, 32));
        if (argc > 2) for (int i = 0; i < 2; i++) [[NSData dataWithBytes:s[i] length:S * S * 4] writeToFile:[NSString stringWithFormat:@"%s.%d", argv[2], i] atomically:NO];
    }
    return bad != 0;
}
