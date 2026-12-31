/* SPDX-License-Identifier: MIT */
/* How finely this Mac's GPU divides the way between two pixels, two texels and two levels: for the steps in the CPU part of the
 * plug-in. Own shaders, no Core Animation. clang -fobjc-arc -framework Metal -framework Foundation gpu_steps.m */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <math.h>
static NSString *const source = @"using namespace metal;\n"
"struct V { float4 at [[position]]; };\n"
"vertex V place(uint i [[vertex_id]], constant float4 *p [[buffer(0)]]) { return {p[i]}; }\n"
"fragment float4 white() { return 1; }\n"
"kernel void between_texels(texture2d<float> t [[texture(0)]], device float *o [[buffer(0)]], uint i [[thread_position_in_grid]]) {\n"
"  constexpr sampler s(filter::linear, coord::pixel, address::clamp_to_edge); o[i] = t.sample(s, float2(.5 + i / 8192., .5)).x; }\n"
"kernel void between_levels(texture2d<float> t [[texture(0)]], device float *o [[buffer(0)]], uint i [[thread_position_in_grid]]) {\n"
"  constexpr sampler s(filter::linear, mip_filter::linear); o[i] = t.sample(s, float2(.5), level(i / 8192.)).x; }\n";
/* the values of 8193 places from 0 to 1: how many different ones, and where the first ones begin */
static void tell(const char *what, const float *v) {
    int n = 1;
    printf("%s: begins with %g;", what, v[0]);
    double least = 8192, most = 0;
    int last = -1;
    for (int i = 1; i <= 8192; i++) if (v[i] != v[i - 1]) {
        if (n < 5) printf(" from %d/8192 on %.6f;", i, v[i]);
        if (last >= 0) least = fmin(least, i - last), most = fmax(most, i - last);
        last = i, n++;
    }
    printf(" %d values in all, a new one every %g to %g of 8192\n", n, least, most);
}
int main(void) {
    id<MTLDevice> d = MTLCreateSystemDefaultDevice();
    NSError *e = nil;
    id<MTLLibrary> l = [d newLibraryWithSource:source options:nil error:&e];
    if (!l) return puts(e.description.UTF8String), 1;
    id<MTLCommandQueue> q = [d newCommandQueue];
    printf("%s\n", d.name.UTF8String);
    id<MTLBuffer> o = [d newBufferWithLength:8193 * 4 options:MTLResourceStorageModeShared];
    for (int k = 0; k < 2; k++) {
        MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR16Float width:2 height:2 mipmapped:k];
        id<MTLTexture> x = [d newTextureWithDescriptor:t];
        const __fp16 rows[4] = {0, 1, 0, 1}, none[4] = {0}, one = 1;
        [x replaceRegion:MTLRegionMake2D(0, 0, 2, 2) mipmapLevel:0 withBytes:k ? none : rows bytesPerRow:4];
        if (k) [x replaceRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:1 withBytes:&one bytesPerRow:2];
        id<MTLCommandBuffer> b = [q commandBuffer];
        id<MTLComputeCommandEncoder> c = [b computeCommandEncoder];
        [c setComputePipelineState:[d newComputePipelineStateWithFunction:[l newFunctionWithName:k ? @"between_levels" : @"between_texels"] error:&e]];
        [c setTexture:x atIndex:0], [c setBuffer:o offset:0 atIndex:0];
        [c dispatchThreads:MTLSizeMake(8193, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)], [c endEncoding], [b commit], [b waitUntilCompleted];
        tell(k ? "from level to level" : "from texel to texel", o.contents);
    }
    /* A triangle's left side at X + .5 + i / 8192, or its upper side: up to which i is the pixel X still drawn? Then a side that leans by
     * 1/16 pixel over 64 rows, moved in the same way: in how many places do pixels change? */
    enum { N = 256 };
    MTLRenderPipelineDescriptor *p = [MTLRenderPipelineDescriptor new];
    p.vertexFunction = [l newFunctionWithName:@"place"], p.fragmentFunction = [l newFunctionWithName:@"white"], p.colorAttachments[0].pixelFormat = MTLPixelFormatR8Unorm;
    id<MTLRenderPipelineState> s = [d newRenderPipelineStateWithDescriptor:p error:&e];
    MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Unorm width:N height:N mipmapped:NO];
    t.usage = MTLTextureUsageRenderTarget, t.storageMode = MTLStorageModeShared;
    id<MTLTexture> x = [d newTextureWithDescriptor:t];
    static uint8_t now[N * N];
    for (int side = 0; side < 2; side++) for (int at = 3; at < N; at += 83) {
        int last = -999;
        for (int i = -64; i <= 64; i++) @autoreleasepool {
            const float a = (at + .5 + i / 8192.) / (N / 2.) - 1, big = 5;
            const float v[3][4] = {{side ? -big : a, side ? -a : -big, 0, 1}, {side ? big : a, side ? -a : big, 0, 1}, {side ? 0 : big, side ? -big : 0, 0, 1}};
            MTLRenderPassDescriptor *r = [MTLRenderPassDescriptor new];
            r.colorAttachments[0].texture = x, r.colorAttachments[0].loadAction = MTLLoadActionClear, r.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLCommandBuffer> b = [q commandBuffer];
            id<MTLRenderCommandEncoder> c = [b renderCommandEncoderWithDescriptor:r];
            [c setRenderPipelineState:s], [c setVertexBytes:v length:sizeof(v) atIndex:0], [c drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3], [c endEncoding], [b commit], [b waitUntilCompleted];
            [x getBytes:now bytesPerRow:N fromRegion:MTLRegionMake2D(0, 0, N, N) mipmapLevel:0];
            const int in = side ? now[at * N + N / 2] : now[N / 2 * N + at];
            if (in) last = i;
        }
        printf("%s side at %d.5 + i / 8192: the pixel is drawn up to i = %d\n", side ? "upper" : "left", at, last);
    }
    return 0;
}
