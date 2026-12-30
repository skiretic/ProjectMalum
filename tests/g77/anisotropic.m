/* A floor that runs away from the camera, with anisotropic filtering, on this Mac's GPU and on ours: anisotropic PLUGIN.bundle [OUT]
 * The texture is fine stripes in the direction of view, the smaller levels are plain grey: where stripes are left, the filter works. OUT gets both pictures. */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#ifdef DEVICE
#include <IOKit/IOKitLib.h>
static mach_port_t host_service(void) { return IOServiceGetMatchingService(0, IOServiceMatching("IOAccelerator")); }
#else
#include <mach/mach.h>
mach_port_t host_service(void);
#endif
@interface NSObject (Plugin)
- (id)initWithAcceleratorPort:(mach_port_t)port;
@end
enum { W = 256, H = 128, SIDE = 256 };
static int run(id<MTLDevice> d, int most, uint32_t *out) {
    NSError *e = nil;
    id<MTLLibrary> l = [d newLibraryWithSource:@"#include <metal_stdlib>\nusing namespace metal; struct V { float4 p [[position]]; float2 at; };"
        "vertex V v(uint i [[vertex_id]]) { float2 a(i & 1 ? 8 : -8, i >> 1 ? 40 : 1); return {float4(a.x, -1, a.y * .5, a.y), a * float2(.25, .25)}; }"
        "fragment float4 f(V in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) { return t.sample(s, in.at); }" options:nil error:&e];
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction = [l newFunctionWithName:@"v"], pd.fragmentFunction = [l newFunctionWithName:@"f"], pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    id<MTLRenderPipelineState> p = [d newRenderPipelineStateWithDescriptor:pd error:&e];
    if (!p) return printf("no pipeline: %s\n", e.description.UTF8String), 0;
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:SIDE height:SIDE mipmapped:YES];
    td.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> t = [d newTextureWithDescriptor:td];
    for (int level = 0; SIDE >> level; level++) {
        static uint32_t pixel[SIDE * SIDE];
        const int w = SIDE >> level;
        for (int i = 0; i < w * w; i++) pixel[i] = level > 2 ? 0xff808080 : (i % w) << level & 32 ? 0xffffffff : 0xff000000;
        [t replaceRegion:MTLRegionMake2D(0, 0, w, w) mipmapLevel:level withBytes:pixel bytesPerRow:w * 4];
    }
    MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
    sd.minFilter = sd.magFilter = MTLSamplerMinMagFilterLinear, sd.mipFilter = MTLSamplerMipFilterLinear, sd.maxAnisotropy = most;
    sd.sAddressMode = sd.tAddressMode = MTLSamplerAddressModeRepeat;
    td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget, td.storageMode = MTLStorageModePrivate;
    MTLRenderPassDescriptor *r = [MTLRenderPassDescriptor renderPassDescriptor];
    r.colorAttachments[0].texture = [d newTextureWithDescriptor:td], r.colorAttachments[0].loadAction = MTLLoadActionClear, r.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLCommandBuffer> b = [[d newCommandQueue] commandBuffer];
    id<MTLRenderCommandEncoder> q = [b renderCommandEncoderWithDescriptor:r];
    [q setRenderPipelineState:p], [q setFragmentTexture:t atIndex:0], [q setFragmentSamplerState:[d newSamplerStateWithDescriptor:sd] atIndex:0];
    [q drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4], [q endEncoding];
    id<MTLBuffer> o = [d newBufferWithLength:W * H * 4 options:MTLResourceStorageModeShared];
    id<MTLBlitCommandEncoder> c = [b blitCommandEncoder];
    [c copyFromTexture:r.colorAttachments[0].texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(W, H, 1) toBuffer:o destinationOffset:0 destinationBytesPerRow:W * 4 destinationBytesPerImage:W * H * 4];
    [c endEncoding], [b commit], [b waitUntilCompleted];
    if (b.status != MTLCommandBufferStatusCompleted) return printf("failed: %s\n", b.error.description.UTF8String), 0;
    return memcpy(out, o.contents, W * H * 4), 1;
}
/* how strong the stripes are in the lower half, where the floor is: the mean distance from grey */
static double stripes(const uint32_t *p) {
    double sum = 0;
    for (int i = W * H / 2; i < W * H; i++) sum += abs((int)(p[i] >> 8 & 255) - 128) / 127.;
    return sum / (W * H / 2);
}
int main(int argc, char **argv) {
    static uint32_t a[W * H], o[W * H];
    int bad = 0;
    setvbuf(stdout, NULL, _IOLBF, 0), setenv("MALUM_G77_APP", "1", 0);
    @autoreleasepool {
        NSBundle *b = [NSBundle bundleWithPath:@(argc > 1 ? argv[1] : "")];
        id<MTLDevice> ours = [b load] ? [[b.principalClass alloc] initWithAcceleratorPort:host_service()] : nil, apple = MTLCreateSystemDefaultDevice();
        if (!ours) return printf("no plug-in\n"), 2;
        /* on the device both are ours: then the numbers of a Mac */
        static const int most[] = {1, 2, 4, 8, 16};
        for (int k = 0; k < 5; k++) {
            if (!run(apple, most[k], a) || !run(ours, most[k], o)) return 1;
            const double x = stripes(a), y = stripes(o);
            const int ok = fabs(x - y) < .04;
            printf("up to %d samples: stripes %.3f, ours %.3f, %s\n", most[k], x, y, ok ? "PASSED" : "FAILED"), bad += !ok;
            if (argc > 2) for (int i = 0; i < 2; i++) [[NSData dataWithBytes:i ? o : a length:sizeof(a)] writeToFile:[NSString stringWithFormat:@"%s.%d.%s", argv[2], most[k], i ? "ours" : "apple"] atomically:NO];
        }
    }
    return bad != 0;
}
