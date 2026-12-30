// SPDX-License-Identifier: MIT
/* ASTC textures with blocks of 8x8 pixels, plain and sRGB, sampled by a fragment function on this Mac's GPU and on ours:
 * astc PLUGIN.bundle. Every block has one color of its own, so a block that lands in the wrong place shows. The software GPU also looks at
 * the bit in the texture's descriptor that says its pixels don't lie in rows. */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <mach/mach.h>
mach_port_t host_service(void);
@interface NSObject (Plugin)
- (id)initWithAcceleratorPort:(mach_port_t)port;
@end
enum { SIDE = 64, BLOCKS = SIDE / 8, N = SIDE * SIDE };
static uint8_t color(int x, int y, int channel) {
    return channel == 0 ? x * 32 + 16 : channel == 1 ? y * 32 + 16 : channel == 2 ? (x ^ y) * 32 : 255;
}
static int run(id<MTLDevice> d, MTLPixelFormat format, uint8_t *out) {
    NSError *e = nil;
    id<MTLLibrary> l = [d newLibraryWithSource:@"#include <metal_stdlib>\nusing namespace metal; struct V { float4 p [[position]]; };"
        "vertex V v(uint i [[vertex_id]]) { return {float4((i & 1) * 4. - 1, (i >> 1) * 4. - 1, 0, 1)}; }\n"
        "fragment float4 f(V in [[stage_in]], texture2d<float> t [[texture(0)]]) { constexpr sampler s(coord::pixel); return t.sample(s, in.p.xy); }" options:nil error:&e];
    if (!l) return printf("no functions: %s\n", e.description.UTF8String), 0;
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction = [l newFunctionWithName:@"v"], pd.fragmentFunction = [l newFunctionWithName:@"f"], pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    id<MTLRenderPipelineState> p = [d newRenderPipelineStateWithDescriptor:pd error:&e];
    if (!p) return printf("no pipeline: %s\n", e.description.UTF8String), 0;
    uint8_t blocks[BLOCKS][BLOCKS][16];
    for (int y = 0; y < BLOCKS; y++) for (int x = 0; x < BLOCKS; x++) { /* a block of one color: its mark, then four times 16 bits */
        memcpy(blocks[y][x], (uint8_t[8]){0xfc, 0xfd, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff}, 8);
        for (int c = 0; c < 4; c++) blocks[y][x][8 + 2 * c] = blocks[y][x][9 + 2 * c] = color(x, y, c);
    }
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:SIDE height:SIDE mipmapped:NO];
    id<MTLTexture> from = [d newTextureWithDescriptor:td];
    [from replaceRegion:MTLRegionMake2D(0, 0, SIDE, SIDE) mipmapLevel:0 withBytes:blocks bytesPerRow:BLOCKS * 16];
    td.pixelFormat = MTLPixelFormatRGBA8Unorm, td.usage = MTLTextureUsageRenderTarget;
    id<MTLTexture> to = [d newTextureWithDescriptor:td];
    MTLRenderPassDescriptor *r = [MTLRenderPassDescriptor renderPassDescriptor];
    r.colorAttachments[0].texture = to, r.colorAttachments[0].loadAction = MTLLoadActionClear, r.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLCommandBuffer> b = [[d newCommandQueue] commandBuffer];
    id<MTLRenderCommandEncoder> q = [b renderCommandEncoderWithDescriptor:r];
    [q setRenderPipelineState:p], [q setFragmentTexture:from atIndex:0], [q drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3], [q endEncoding];
    id<MTLBuffer> o = [d newBufferWithLength:N * 4 options:MTLResourceStorageModeShared];
    id<MTLBlitCommandEncoder> c = [b blitCommandEncoder];
    [c copyFromTexture:to sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(SIDE, SIDE, 1) toBuffer:o destinationOffset:0 destinationBytesPerRow:SIDE * 4 destinationBytesPerImage:N * 4];
    [c endEncoding], [b commit], [b waitUntilCompleted];
    if (b.status != MTLCommandBufferStatusCompleted) return printf("failed: %s\n", b.error.description.UTF8String), 0;
    return memcpy(out, o.contents, N * 4), 1;
}
int main(int argc, char **argv) {
    static uint8_t a[N * 4], o[N * 4];
    int bad = 0;
    setvbuf(stdout, NULL, _IOLBF, 0), setenv("MALUM_G77_APP", "1", 0);
    @autoreleasepool {
        NSBundle *b = [NSBundle bundleWithPath:@(argc > 1 ? argv[1] : "")];
        id<MTLDevice> ours = [b load] ? [[b.principalClass alloc] initWithAcceleratorPort:host_service()] : nil, apple = MTLCreateSystemDefaultDevice();
        if (!ours || !apple) return printf("no plug-in, or no GPU\n"), 2;
        for (int srgb = 0; srgb < 2; srgb++) {
            const MTLPixelFormat format = srgb ? MTLPixelFormatASTC_8x8_sRGB : MTLPixelFormatASTC_8x8_LDR;
            const int ok = run(apple, format, a) && run(ours, format, o);
            int w = 0, known = 0;
            for (int i = 0; ok && i < N * 4; i++) w += abs(a[i] - o[i]) > 2, known += !srgb && abs(o[i] - color(i / 4 % SIDE / 8, i / 4 / SIDE / 8, i % 4)) > 2;
            printf("ASTC 8x8%s: %d values differ from this Mac's, %d from the known ones, %s\n", srgb ? " sRGB" : "", w, known, ok && !w && !known ? "PASSED" : "FAILED"), bad += !ok || w || known;
        }
    }
    return bad != 0;
}
