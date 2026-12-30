/* SPDX-License-Identifier: MIT */
/* A vertex function that names its layer, in passes with one layer, on this Mac's GPU and on ours: one_layer PLUGIN.bundle
 * MoltenVK copies pictures this way: into slice 1 of an array, whose other slices must not change. */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <mach/mach.h>
mach_port_t host_service(void);
@interface NSObject (Plugin)
- (id)initWithAcceleratorPort:(mach_port_t)port;
@end
enum { W = 96, H = 64, N = W * H * 3 };
/* reads: the fragment function takes the layer in; length: what the pass gives as its number of layers */
static int run(id<MTLDevice> d, int reads, int length, uint32_t *out) {
    NSError *e = nil;
    MTLCompileOptions *how = [MTLCompileOptions new];
    how.preprocessorMacros = @{@"READS" : @(reads)};
    id<MTLLibrary> l = [d newLibraryWithSource:@"#include <metal_stdlib>\nusing namespace metal; struct V { float4 p [[position]]; float2 at; uint l [[render_target_array_index]]; };"
        "vertex V v(uint i [[vertex_id]], uint n [[instance_id]]) { float2 a(i & 1, i >> 1); return {float4(a * 1.5 - .75, 0, 1), a, n}; }\n"
        "#if READS\nfragment float4 f(V in [[stage_in]]) { return float4(in.at, in.l ? 1. : .25, 1); }\n"
        "#else\nstruct F { float2 at; }; fragment float4 f(F in [[stage_in]]) { return float4(in.at, .5, 1); }\n#endif" options:how error:&e];
    if (!l) return printf("no functions: %s\n", e.description.UTF8String), 0;
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction = [l newFunctionWithName:@"v"], pd.fragmentFunction = [l newFunctionWithName:@"f"];
    pd.inputPrimitiveTopology = MTLPrimitiveTopologyClassTriangle, pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    id<MTLRenderPipelineState> p = [d newRenderPipelineStateWithDescriptor:pd error:&e];
    if (!p) return printf("no pipeline: %s\n", e.description.UTF8String), 0;
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:NO];
    td.textureType = MTLTextureType2DArray, td.arrayLength = 3, td.usage = MTLTextureUsageRenderTarget, td.storageMode = MTLStorageModePrivate;
    id<MTLTexture> t = [d newTextureWithDescriptor:td];
    id<MTLCommandBuffer> b = [[d newCommandQueue] commandBuffer];
    for (int i = 0; i < 4; i++) { /* three slices cleared, then slice 1 drawn on */
        MTLRenderPassDescriptor *r = [MTLRenderPassDescriptor renderPassDescriptor];
        r.colorAttachments[0].texture = t, r.colorAttachments[0].slice = i < 3 ? i : 1, r.colorAttachments[0].storeAction = MTLStoreActionStore;
        r.colorAttachments[0].loadAction = i < 3 ? MTLLoadActionClear : MTLLoadActionLoad, r.colorAttachments[0].clearColor = MTLClearColorMake(i / 4., .25, 1, 1);
        if (i == 3) r.renderTargetArrayLength = length;
        id<MTLRenderCommandEncoder> q = [b renderCommandEncoderWithDescriptor:r];
        if (i == 3) [q setRenderPipelineState:p], [q drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4 instanceCount:1];
        [q endEncoding];
    }
    id<MTLBuffer> o = [d newBufferWithLength:N * 4 options:MTLResourceStorageModeShared];
    id<MTLBlitCommandEncoder> q = [b blitCommandEncoder];
    for (int i = 0; i < 3; i++) [q copyFromTexture:t sourceSlice:i sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(W, H, 1) toBuffer:o destinationOffset:W * H * 4 * i destinationBytesPerRow:W * 4 destinationBytesPerImage:W * H * 4];
    [q endEncoding], [b commit], [b waitUntilCompleted];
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
        for (int k = 0; k < 4; k++) {
            int w = 0, drawn = 0;
            const int ok = run(apple, k & 1, k >> 1, a) && run(ours, k & 1, k >> 1, o);
            for (int i = 0; ok && i < N * 4; i++) w += abs(((uint8_t *)a)[i] - ((uint8_t *)o)[i]) > 2;
            for (int i = W * H; ok && i < 2 * W * H; i++) drawn += a[i] != a[W * H];
            printf("layers in the pass %d, layer read %d: %d values differ, %d pixels drawn, %s\n", k >> 1, k & 1, w, drawn, ok && !w && drawn ? "PASSED" : "FAILED"), bad += !ok || w || !drawn;
        }
    }
    return bad != 0;
}
