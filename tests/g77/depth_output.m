/* SPDX-License-Identifier: MIT */
/* A fragment function that gives the depth, on this Mac's GPU and on ours: depth_output PLUGIN.bundle
 * In a pass without a depth target (SuperTuxKart's lights), with one that nothing is tested against, and with a test. */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <mach/mach.h>
mach_port_t host_service(void);
@interface NSObject (Plugin)
- (id)initWithAcceleratorPort:(mach_port_t)port;
@end
enum { W = 96, H = 64, N = W * H };
static int run(id<MTLDevice> d, int target, int test, uint32_t *out) {
    NSError *e = nil;
    id<MTLLibrary> l = [d newLibraryWithSource:@"#include <metal_stdlib>\nusing namespace metal; struct V { float4 p [[position]]; float2 at; }; struct F { float4 c [[color(0)]]; float z [[depth(any)]]; };"
        "vertex V v(uint i [[vertex_id]]) { float2 a(i & 1, i >> 1); return {float4(a * 1.5 - .75, .5, 1), a}; }"
        "fragment F f(V in [[stage_in]], constant int &n [[buffer(0)]]) { float s = 0; for (int i = 0; i < n; i++) { if (in.at.x * 8 < i) continue; s += .1; } return {float4(in.at, s, 1), in.at.x}; }" options:nil error:&e];
    if (!l) return printf("no functions: %s\n", e.description.UTF8String), 0;
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction = [l newFunctionWithName:@"v"], pd.fragmentFunction = [l newFunctionWithName:@"f"], pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float; /* Apple's compiler wants it in any case */
    id<MTLRenderPipelineState> p = [d newRenderPipelineStateWithDescriptor:pd error:&e];
    if (!p) return printf("no pipeline: %s\n", e.description.UTF8String), 0;
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget, td.storageMode = MTLStorageModePrivate;
    id<MTLTexture> t = [d newTextureWithDescriptor:td], z = nil;
    MTLRenderPassDescriptor *r = [MTLRenderPassDescriptor renderPassDescriptor];
    r.colorAttachments[0].texture = t, r.colorAttachments[0].loadAction = MTLLoadActionClear, r.colorAttachments[0].storeAction = MTLStoreActionStore, r.colorAttachments[0].clearColor = MTLClearColorMake(0, .25, 1, 1);
    if (target) td.pixelFormat = MTLPixelFormatDepth32Float, z = [d newTextureWithDescriptor:td], r.depthAttachment.texture = z, r.depthAttachment.loadAction = MTLLoadActionClear, r.depthAttachment.clearDepth = .6;
    id<MTLCommandBuffer> b = [[d newCommandQueue] commandBuffer];
    id<MTLRenderCommandEncoder> q = [b renderCommandEncoderWithDescriptor:r];
    if (test) {
        MTLDepthStencilDescriptor *sd = [MTLDepthStencilDescriptor new];
        sd.depthCompareFunction = MTLCompareFunctionLess, sd.depthWriteEnabled = YES;
        [q setDepthStencilState:[d newDepthStencilStateWithDescriptor:sd]];
    }
    const int n = 6;
    [q setRenderPipelineState:p], [q setFragmentBytes:&n length:sizeof(n) atIndex:0];
    [q drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4], [q endEncoding];
    id<MTLBuffer> o = [d newBufferWithLength:N * 4 options:MTLResourceStorageModeShared];
    id<MTLBlitCommandEncoder> c = [b blitCommandEncoder];
    [c copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(W, H, 1) toBuffer:o destinationOffset:0 destinationBytesPerRow:W * 4 destinationBytesPerImage:N * 4];
    [c endEncoding], [b commit], [b waitUntilCompleted];
    if (b.status != MTLCommandBufferStatusCompleted) return printf("failed: %s\n", b.error.description.UTF8String), 0;
    return memcpy(out, o.contents, N * 4), 1;
}
int main(int argc, char **argv) {
    static uint32_t a[N], o[N];
    int bad = 0;
    setvbuf(stdout, NULL, _IOLBF, 0), setenv("MALUM_G77_APP", "1", 0);
    @autoreleasepool {
        NSBundle *b = [NSBundle bundleWithPath:@(argc > 1 ? argv[1] : "")];
        id<MTLDevice> ours = [b load] ? [[b.principalClass alloc] initWithAcceleratorPort:host_service()] : nil, apple = MTLCreateSystemDefaultDevice();
        if (!ours || !apple) return printf("no plug-in, or no GPU\n"), 2;
        for (int k = 0; k < 3; k++) {
            int w = 0, drawn = 0;
            const int ok = run(apple, k > 0, k > 1, a) && run(ours, k > 0, k > 1, o);
            for (int i = 0; ok && i < N * 4; i++) w += abs(((uint8_t *)a)[i] - ((uint8_t *)o)[i]) > 2;
            for (int i = 0; ok && i < N; i++) drawn += a[i] != a[0];
            printf("%s: %d values differ, %d pixels drawn, %s\n", k ? k > 1 ? "depth tested" : "depth target, no test" : "no depth target", w, drawn, ok && !w && drawn ? "PASSED" : "FAILED"), bad += !ok || w || !drawn;
        }
    }
    return bad != 0;
}
