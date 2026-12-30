/* SPDX-License-Identifier: MIT */
/* 16-bit depth that is stored by one pass and loaded by the next, on this Mac's GPU and on ours: depth16 PLUGIN.bundle */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <mach/mach.h>
mach_port_t host_service(void);
@interface NSObject (Plugin)
- (id)initWithAcceleratorPort:(mach_port_t)port;
@end
enum { W = 100, H = 70 };
static int run(id<MTLDevice> d, int samples, uint32_t *out, uint16_t *depth) {
    NSError *e = nil;
    id<MTLLibrary> l = [d newLibraryWithSource:@"#include <metal_stdlib>\nusing namespace metal; struct V { float4 p [[position]]; float4 c; };"
        "vertex V v(uint i [[vertex_id]], constant float4 *a [[buffer(0)]]) { return {a[2 * i], a[2 * i + 1]}; } fragment float4 f(V in [[stage_in]]) { return in.c; }" options:nil error:&e];
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction = [l newFunctionWithName:@"v"], pd.fragmentFunction = [l newFunctionWithName:@"f"];
    pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm, pd.depthAttachmentPixelFormat = MTLPixelFormatDepth16Unorm, pd.rasterSampleCount = samples;
    id<MTLRenderPipelineState> p = [d newRenderPipelineStateWithDescriptor:pd error:&e];
    if (!p) return printf("no pipeline: %s\n", e.description.UTF8String), 0;
    MTLDepthStencilDescriptor *sd = [MTLDepthStencilDescriptor new];
    sd.depthCompareFunction = MTLCompareFunctionLess, sd.depthWriteEnabled = YES;
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:W height:H mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget, td.storageMode = MTLStorageModePrivate;
    id<MTLTexture> c = [d newTextureWithDescriptor:td], many = nil, z;
    td.pixelFormat = MTLPixelFormatDepth16Unorm;
    if (samples > 1) td.textureType = MTLTextureType2DMultisample, td.sampleCount = samples;
    z = [d newTextureWithDescriptor:td], td.pixelFormat = MTLPixelFormatBGRA8Unorm;
    if (samples > 1) many = [d newTextureWithDescriptor:td];
    id<MTLCommandBuffer> b = [[d newCommandQueue] commandBuffer];
    for (int n = 0; n < 2; n++) {
        const float t[2][24] = {{-1, -1, .2f, 1, 1, 0, 0, 1, 1, -1, .8f, 1, 0, 1, 0, 1, 0, 1, .5f, 1, 0, 0, 1, 1},
                                {-1, .9f, .7f, 1, 1, 1, 0, 1, 1, .9f, .3f, 1, 0, 1, 1, 1, 0, -1, .5f, 1, 1, 0, 1, 1}};
        MTLRenderPassDescriptor *r = [MTLRenderPassDescriptor renderPassDescriptor];
        r.colorAttachments[0].texture = many ? many : c, r.colorAttachments[0].loadAction = r.depthAttachment.loadAction = n ? MTLLoadActionLoad : MTLLoadActionClear;
        r.colorAttachments[0].storeAction = MTLStoreActionStore;
        if (many && n) r.colorAttachments[0].resolveTexture = c, r.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
        r.depthAttachment.texture = z, r.depthAttachment.clearDepth = .6, r.depthAttachment.storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> q = [b renderCommandEncoderWithDescriptor:r];
        [q setRenderPipelineState:p], [q setDepthStencilState:[d newDepthStencilStateWithDescriptor:sd]], [q setVertexBytes:t[n] length:96 atIndex:0];
        [q drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3], [q endEncoding];
    }
    id<MTLBuffer> o = [d newBufferWithLength:512 * H options:MTLResourceStorageModeShared], oz = [d newBufferWithLength:512 * H options:MTLResourceStorageModeShared];
    id<MTLBlitCommandEncoder> q = [b blitCommandEncoder];
    [q copyFromTexture:c sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(W, H, 1) toBuffer:o destinationOffset:0 destinationBytesPerRow:512 destinationBytesPerImage:512 * H];
    if (samples == 1) [q copyFromTexture:z sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(W, H, 1) toBuffer:oz destinationOffset:0 destinationBytesPerRow:512 destinationBytesPerImage:512 * H];
    [q endEncoding], [b commit], [b waitUntilCompleted];
    if (b.status != MTLCommandBufferStatusCompleted) return printf("failed: %s\n", b.error.description.UTF8String), 0;
    for (int y = 0; y < H; y++) memcpy(out + y * W, (char *)o.contents + 512 * y, W * 4), memcpy(depth + y * W, (char *)oz.contents + 512 * y, W * 2);
    return 1;
}
int main(int argc, char **argv) {
    static uint32_t a[2][W * H];
    static uint16_t z[2][W * H];
    int bad = 0;
    setvbuf(stdout, NULL, _IOLBF, 0), setenv("MALUM_G77_APP", "1", 0);
    @autoreleasepool {
        NSBundle *b = [NSBundle bundleWithPath:@(argc > 1 ? argv[1] : "")];
        id<MTLDevice> ours = [b load] ? [[b.principalClass alloc] initWithAcceleratorPort:host_service()] : nil;
        if (!ours) return printf("no plug-in\n"), 2;
        for (int s = 1; s <= 4; s += 3) {
            int pixels = 0, depths = 0, drawn = 0;
            const int ok = run(MTLCreateSystemDefaultDevice(), s, a[0], z[0]) && run(ours, s, a[1], z[1]);
            for (int i = 0; i < W * H; i++) {
                int most = 0;
                for (int k = 0; k < 32; k += 8) most = MAX(most, abs((int)(a[0][i] >> k & 255) - (int)(a[1][i] >> k & 255)));
                pixels += most > 2, depths += abs(z[0][i] - z[1][i]) > 2, drawn += a[0][i] != 0;
            }
            printf("Depth16, %d sample%s: %d of %d pixels drawn, %d differ, %d depths differ  %s\n", s, s > 1 ? "s" : "", drawn, W * H, pixels, depths, ok && drawn && !pixels && !depths ? "ok" : "WRONG");
            bad += !ok || !drawn || pixels || depths;
        }
    }
    printf("Depth16: %s\n", bad ? "FAILED" : "PASSED");
    return bad != 0;
}
