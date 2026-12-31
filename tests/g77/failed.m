/* SPDX-License-Identifier: MIT */
/* A job that the GPU did not finish: failed PLUGIN.bundle [SCENE]
 * Each scene is drawn once to count its jobs, then once for each of them with that job failing, in a program of its own, as the plug-in
 * leaves the GPU alone after a few failures. Then a command buffer has to say Error, or the picture has to be right all the same. "Completed"
 * with a wrong picture is a failure that nobody hears of. After it the same work is done once more with nothing failing, and must be right. */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <mach/mach.h>
mach_port_t host_service(void);
unsigned long host_jobs(void);
void host_spoil(unsigned which); /* the job that comes after so many others */
@interface NSObject (Plugin)
- (id)initWithAcceleratorPort:(mach_port_t)port;
@end
enum { S = 128, SCENES = 6, PASSES = 12 };
static const char *names[SCENES] = {"a pass", "a pass and a copy", "a kernel", "a pass of several jobs", "passes that sample a texture", "4x samples and depth"};
static id<MTLDevice> d;
static id<MTLCommandQueue> q;
static id<MTLRenderPipelineState> plain, many, picture, four;
static id<MTLComputePipelineState> kernel;
static id<MTLDepthStencilState> nearer;
static id<MTLTexture> target, source, samples, depth;
static id<MTLBuffer> out;
static uint32_t noise[S * S];
static id<MTLCommandBuffer> sent[PASSES];
static int count;

static id<MTLRenderPipelineState> pipeline(id<MTLLibrary> l, NSString *v, NSString *f, int n) {
    MTLRenderPipelineDescriptor *p = [MTLRenderPipelineDescriptor new];
    p.vertexFunction = [l newFunctionWithName:v], p.fragmentFunction = [l newFunctionWithName:f], p.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    if (n > 1) p.rasterSampleCount = n, p.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
    NSError *e = nil;
    id<MTLRenderPipelineState> s = [d newRenderPipelineStateWithDescriptor:p error:&e];
    if (!s) printf("%s\n", e.description.UTF8String);
    return s;
}
static id<MTLTexture> texture(MTLPixelFormat f, int n) {
    MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f width:S height:S mipmapped:NO];
    t.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, t.storageMode = n > 1 ? MTLStorageModePrivate : MTLStorageModeShared;
    if (n > 1) t.textureType = MTLTextureType2DMultisample, t.sampleCount = n;
    return [d newTextureWithDescriptor:t];
}
static bool begin(const char *plugin) {
    NSBundle *b = [NSBundle bundleWithPath:@(plugin)];
    d = [b load] ? [[b.principalClass alloc] initWithAcceleratorPort:host_service()] : nil;
    NSError *e = nil;
    id<MTLLibrary> l = [d newLibraryWithSource:@"#include <metal_stdlib>\nusing namespace metal; struct V { float4 p [[position]]; float4 c; };"
        "vertex V v(uint i [[vertex_id]], uint n [[instance_id]]) { float2 a(i & 1, i >> 1 & 1); return {float4(a * 1.6 - .8, .5 - .1 * n, 1), float4(a, n * .5, 1)}; }"
        "vertex V m(uint i [[vertex_id]], constant float &y [[buffer(0)]]) { uint k = i / 3; float2 a(k % 64, k / 64 % 64); float2 b(i % 3 == 1, i % 3 == 2); return {float4((a + b) / 32 - 1, 0, 1), float4(a / 64, y, 1)}; }"
        "fragment float4 f(V in [[stage_in]]) { return in.c; }"
        "fragment float4 t(V in [[stage_in]], texture2d<float> x [[texture(0)]]) { constexpr sampler s(filter::nearest); return x.sample(s, in.c.xy); }"
        "kernel void k(device uint *o [[buffer(0)]], uint i [[thread_position_in_grid]]) { o[i] = i * 2654435761u; }" options:nil error:&e];
    if (!l) return printf("no plug-in or no functions: %s\n", e.description.UTF8String), false;
    plain = pipeline(l, @"v", @"f", 1), many = pipeline(l, @"m", @"f", 1), picture = pipeline(l, @"v", @"t", 1), four = pipeline(l, @"v", @"f", 4);
    kernel = [d newComputePipelineStateWithFunction:[l newFunctionWithName:@"k"] error:&e];
    MTLDepthStencilDescriptor *z = [MTLDepthStencilDescriptor new];
    z.depthCompareFunction = MTLCompareFunctionLess, z.depthWriteEnabled = YES, nearer = [d newDepthStencilStateWithDescriptor:z];
    q = [d newCommandQueue], target = texture(MTLPixelFormatRGBA8Unorm, 1), source = texture(MTLPixelFormatRGBA8Unorm, 1), samples = texture(MTLPixelFormatRGBA8Unorm, 4), depth = texture(MTLPixelFormatDepth32Float, 4);
    out = [d newBufferWithLength:sizeof(noise) options:MTLResourceStorageModeShared];
    for (unsigned i = 0, r = 1; i < S * S; i++) r = r * 1103515245 + 12345, noise[i] = r;
    return plain && many && picture && four && kernel && target && source && samples && depth && out;
}
static id<MTLRenderCommandEncoder> pass(id<MTLCommandBuffer> b, bool four_times) {
    MTLRenderPassDescriptor *r = [MTLRenderPassDescriptor renderPassDescriptor];
    r.colorAttachments[0].texture = four_times ? samples : target, r.colorAttachments[0].loadAction = MTLLoadActionClear, r.colorAttachments[0].storeAction = MTLStoreActionStore, r.colorAttachments[0].clearColor = MTLClearColorMake(0, .25, 1, 1);
    if (four_times) r.colorAttachments[0].resolveTexture = target, r.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve, r.depthAttachment.texture = depth, r.depthAttachment.loadAction = MTLLoadActionClear, r.depthAttachment.clearDepth = 1;
    return [b renderCommandEncoderWithDescriptor:r];
}
/* 'first': with new contents in the texture; other ones for 2, so that no copy of the right ones is left in memory that is used again. True: every command buffer says that it is done. */
static bool draw(int scene, int first, uint32_t *to) {
    count = 0;
    if (first) [source replaceRegion:MTLRegionMake2D(0, 0, S, S) mipmapLevel:0 withBytes:first == 2 ? (const void *)out.contents : noise bytesPerRow:S * 4];
    static const uint32_t grey[S * S];
    [target replaceRegion:MTLRegionMake2D(0, 0, S, S) mipmapLevel:0 withBytes:grey bytesPerRow:S * 4], memset(out.contents, 0, out.length);
    for (int n = 0; n < (scene == 4 ? PASSES : 1); n++) {
        id<MTLCommandBuffer> b = sent[count++] = [q commandBuffer];
        if (scene == 2) {
            id<MTLComputeCommandEncoder> c = [b computeCommandEncoder];
            [c setComputePipelineState:kernel], [c setBuffer:out offset:0 atIndex:0], [c dispatchThreads:MTLSizeMake(S * S, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)], [c endEncoding], [b commit];
            continue;
        }
        id<MTLRenderCommandEncoder> e = pass(b, scene == 5);
        [e setRenderPipelineState:scene == 3 ? many : scene == 4 ? picture : scene == 5 ? four : plain];
        if (scene == 5) [e setDepthStencilState:nearer];
        if (scene == 4) [e setFragmentTexture:source atIndex:0];
        for (int i = 0; scene == 3 && i < 4; i++) {
            const float y = i / 4.f;
            [e setVertexBytes:&y length:4 atIndex:0], [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:240000];
        }
        if (scene != 3) [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4 instanceCount:scene == 4 ? 1 : 2];
        [e endEncoding];
        if (scene == 1) {
            id<MTLBlitCommandEncoder> c = [b blitCommandEncoder];
            [c copyFromTexture:target sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(S, S, 1) toBuffer:out destinationOffset:0 destinationBytesPerRow:S * 4 destinationBytesPerImage:S * S * 4], [c endEncoding];
        }
        [b commit];
    }
    bool good = true;
    for (int i = 0; i < count; i++) {
        [sent[i] waitUntilCompleted], good &= sent[i].status == MTLCommandBufferStatusCompleted;
        if (sent[i].status == MTLCommandBufferStatusError && !sent[i].error) printf("Error, but no error object\n"), exit(1);
    }
    if (scene == 1 || scene == 2) memcpy(to, out.contents, S * S * 4);
    else [target getBytes:to bytesPerRow:S * 4 fromRegion:MTLRegionMake2D(0, 0, S, S) mipmapLevel:0];
    return good;
}
/* Exit: 0 Error, or drawn again; 1 a failure that nobody is told; 2 it can't be tested; 3 no job has such a number */
static int one(const char *plugin, int scene, int job) {
    static uint32_t right[S * S], x[S * S], y[S * S];
    if (!begin(plugin)) return 2;
    const unsigned long before = host_jobs();
    if (!draw(scene, 1, right)) return printf("%s: fails by itself: %s\n", names[scene], sent[0].error.localizedDescription.UTF8String), 2;
    const unsigned jobs = (unsigned)(host_jobs() - before);
    if (job >= (int)jobs) return 3;
    memset(out.contents, 0x5a, out.length);
    if (!draw(scene, 2, x)) return 2;
    host_spoil(job);
    const bool good = draw(scene, 1, x), same = !memcmp(x, right, sizeof(x));
    host_spoil(~0u);
    NSString *why = nil;
    for (int i = 0; i < count && !why; i++) why = sent[i].error.localizedDescription;
    const bool again = draw(scene, 0, y), healed = again && !memcmp(y, right, sizeof(y));
    const bool bad = (good && !same) || !healed;
    printf("%s, job %d of %u: %s, the picture is %s; next time %s%s%s%s\n", names[scene], job + 1, jobs, good ? "Completed" : "Error", same ? "right" : "wrong", !again ? "Error" : healed ? "right" : "Completed, and wrong",
           why ? " | " : "", why ? why.UTF8String : "", bad ? "  WRONG" : "");
    return bad;
}
int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0), setenv("MALUM_G77_APP", "1", 0), setenv("MALUM_TILED", "1", 0);
    if (argc < 2) return 2;
    @autoreleasepool {
        if (argc > 3) return one(argv[1], atoi(argv[2]), atoi(argv[3]));
        int bad = 0, tested = 0;
        for (int s = 0; s < SCENES; s++)
            for (int j = 0; (argc < 3 || atoi(argv[2]) == s) && j < 64; j++) {
                NSTask *t = [NSTask new];
                t.executableURL = [NSURL fileURLWithPath:@(argv[0])], t.arguments = @[ @(argv[1]), @(s).stringValue, @(j).stringValue ];
                [t launchAndReturnError:NULL], [t waitUntilExit];
                const int r = t.terminationReason == NSTaskTerminationReasonExit ? t.terminationStatus : 99;
                if (r == 3) break;
                tested++, bad += r != 0;
                if (r > 1) printf("%s, job %d: exit %d\n", names[s], j + 1, r);
                if (r == 2) break;
            }
        printf("failed: %s, %d failures, %d hidden or worse\n", bad || !tested ? "FAILED" : "PASSED", tested, bad);
        return bad || !tested;
    }
}
