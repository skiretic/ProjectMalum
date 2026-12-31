/* SPDX-License-Identifier: MIT */
/* What lies before the near or behind the far plane, in Metal: dropped, or kept with the depth of the plane, for some depth ranges
 * of the viewport. The depth target is compared with what Metal's rules give.
 *   depth_clip PLUGIN.bundle   on a Mac, on the simulated GPU. MAC=1: on this Mac's own
 *   depth_clip-device          on the GPU that Metal finds */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <mach/mach.h>
#include <math.h>
mach_port_t host_service(void);
@interface NSObject (Plugin)
- (id)initWithAcceleratorPort:(mach_port_t)port;
@end
enum { W = 128, H = 32, N = W * H };
static const float clear = .9;
/* a surface whose depth goes from -.5 at the left edge to 1.5 at the right one, before the range is applied */
static int run(id<MTLDevice> d, MTLDepthClipMode mode, float near, float far) {
    NSError *e = nil;
    id<MTLLibrary> l = [d newLibraryWithSource:@"#include <metal_stdlib>\nusing namespace metal; vertex float4 v(uint i [[vertex_id]]) { float2 a(i & 1, i >> 1); return float4(a * 2 - 1, a.x * 2 - .5, 1); }" options:nil error:&e];
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction = [l newFunctionWithName:@"v"], pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
    id<MTLRenderPipelineState> p = l ? [d newRenderPipelineStateWithDescriptor:pd error:&e] : nil;
    if (!p) return printf("no pipeline: %s\n", e.description.UTF8String), N;
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:W height:H mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget, td.storageMode = MTLStorageModePrivate;
    id<MTLTexture> z = [d newTextureWithDescriptor:td];
    MTLRenderPassDescriptor *r = [MTLRenderPassDescriptor renderPassDescriptor];
    r.depthAttachment.texture = z, r.depthAttachment.loadAction = MTLLoadActionClear, r.depthAttachment.storeAction = MTLStoreActionStore, r.depthAttachment.clearDepth = clear;
    MTLDepthStencilDescriptor *sd = [MTLDepthStencilDescriptor new];
    sd.depthCompareFunction = MTLCompareFunctionAlways, sd.depthWriteEnabled = YES;
    id<MTLCommandBuffer> b = [[d newCommandQueue] commandBuffer];
    id<MTLRenderCommandEncoder> q = [b renderCommandEncoderWithDescriptor:r];
    [q setRenderPipelineState:p], [q setDepthStencilState:[d newDepthStencilStateWithDescriptor:sd]], [q setDepthClipMode:mode], [q setViewport:(MTLViewport){0, 0, W, H, near, far}];
    [q drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4], [q endEncoding];
    id<MTLBuffer> o = [d newBufferWithLength:N * 4 options:MTLResourceStorageModeShared];
    id<MTLBlitCommandEncoder> c = [b blitCommandEncoder];
    [c copyFromTexture:z sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(W, H, 1) toBuffer:o destinationOffset:0 destinationBytesPerRow:W * 4 destinationBytesPerImage:N * 4];
    [c endEncoding], [b commit], [b waitUntilCompleted];
    if (b.status != MTLCommandBufferStatusCompleted) return printf("failed: %s\n", b.error.description.UTF8String), N;
    int wrong = 0;
    for (int i = 0; i < N; i++) {
        const float at = (i % W + .5f) / W * 2 - .5f, inside = fminf(fmaxf(at, 0), 1); /* no pixel's middle is on a plane */
        const float want = mode == MTLDepthClipModeClip && at != inside ? clear : near + inside * (far - near);
        wrong += fabsf(((const float *)o.contents)[i] - want) > 1e-4;
    }
    return wrong;
}
int main(int argc, char **argv) {
    static const float ranges[][2] = {{0, 1}, {.25, .5}, {1, 0}, {.75, .25}};
    int bad = 0;
    setvbuf(stdout, NULL, _IOLBF, 0), setenv("MALUM_G77_APP", "1", 0);
    @autoreleasepool {
        id<MTLDevice> d = nil;
#ifndef DEVICE
        NSBundle *b = [NSBundle bundleWithPath:@(argc > 1 ? argv[1] : "")];
        if (!getenv("MAC") && !(d = [b load] ? [[b.principalClass alloc] initWithAcceleratorPort:host_service()] : nil)) return printf("no plug-in\n"), 2;
#endif
        if (!d) d = MTLCreateSystemDefaultDevice();
        if (!d) return printf("no GPU\n"), 2;
        for (int k = 0; k < 8; k++) {
            const float *range = ranges[k / 2];
            const int wrong = run(d, k & 1 ? MTLDepthClipModeClamp : MTLDepthClipModeClip, range[0], range[1]);
            printf("%s, range %.2f to %.2f: %d of %d pixels wrong, %s\n", k & 1 ? "clamp" : "clip", range[0], range[1], wrong, N, wrong ? "FAILED" : "PASSED"), bad += wrong != 0;
        }
    }
    return bad != 0;
}
