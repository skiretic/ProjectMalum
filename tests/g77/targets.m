/* Eight colour attachments, written, loaded and blended, with one sample and with four, and a scene of SceneKit, on this Mac's GPU and
 * on ours: targets PLUGIN.bundle */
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
        if (scene(apple, s[0]) && scene(ours, s[1])) printf("SceneKit: %d values off by more than 4, %d by more than 32\n", differ(s[0], s[1], S * S, 4), differ(s[0], s[1], S * S, 32));
        if (argc > 2) for (int i = 0; i < 2; i++) [[NSData dataWithBytes:s[i] length:S * S * 4] writeToFile:[NSString stringWithFormat:@"%s.%d", argv[2], i] atomically:NO];
    }
    return bad != 0;
}
