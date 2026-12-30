/* SPDX-License-Identifier: MIT */
/* texture_clean: textures that jobs sample while the CPU, kernels, blits and passes write to them now and then.
 *   texture_clean PLUGIN.bundle|- OUT [REFERENCE]     writes all pictures to OUT and compares them with those of another run, bit for bit
 * Without MALUM_TEXTURE_CLEAN=0 the plug-in writes a texture out of the CPU's caches once and tells the kernel to leave it alone. With G77_CACHE=1 and a plug-in with
 * diagnostics the software GPU looks at each job: UNCLEAN is a line that was still in the cache. */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#ifdef DEVICE
#include <IOKit/IOKitLib.h>
static int host_refuse, host_texture;
static mach_port_t host_service(void) { return IOServiceGetMatchingService(0, IOServiceMatching("IOAccelerator")); }
#else
mach_port_t host_service(void);
extern int host_refuse, host_texture;
#endif
@interface NSObject (Plugin)
- (id)initWithAcceleratorPort:(mach_port_t)port;
@end
enum { SIDE = 64 };
static NSString *const src = @"#include <metal_stdlib>\nusing namespace metal;\n"
    "struct V{float4 at[[position]];float2 p;float4 c;};\n"
    "vertex V v(uint i[[vertex_id]]){V o;float2 p=float2(i&1,i>>1)*2;o.at=float4(p*2-1,0,1);o.p=p;o.c=0;return o;}\n"
    "vertex V vt(uint i[[vertex_id]],texture2d<float> t[[texture(0)]]){V o;float2 p=float2(i&1,i>>1)*2;o.at=float4(p*2-1,0,1);o.p=p;o.c=t.read(uint2(i*5,i*3));return o;}\n"
    "constexpr sampler s(filter::linear,mip_filter::linear,address::repeat);\n"
    "fragment float4 f(V in[[stage_in]],texture2d<float> t[[texture(0)]]){return t.sample(s,in.p)+t.read(uint2(in.p*50))*.3+in.c;}\n"
    "kernel void k(uint2 i[[thread_position_in_grid]],texture2d<float,access::write> t[[texture(0)]]){t.write(float4(i.x%7/7.,i.y%5/5.,.5,1),i);}\n"
    "kernel void kr(uint2 i[[thread_position_in_grid]],texture2d<float> t[[texture(0)]],device float4 *b[[buffer(0)]]){b[i.x+i.y*8]=t.read(i);}\n"
    "fragment float4 paint(V in[[stage_in]]){return float4(in.p*.5,fract(in.p.x*9),1);}\n";
static id<MTLDevice> d;
static id<MTLCommandQueue> q;
static id<MTLLibrary> lib;
static id<MTLRenderPipelineState> plain, vertex, paint;
static id<MTLTexture> target;
static id<MTLBuffer> buffer;
static NSMutableData *all;
static NSData *ref;
static int bad;
static unsigned seed = 1;
static id<MTLRenderPipelineState> make_pipe(NSString *vs, NSString *fs) {
    MTLRenderPipelineDescriptor *x = [[[MTLRenderPipelineDescriptor alloc] init] autorelease];
    x.vertexFunction = [[lib newFunctionWithName:vs] autorelease], x.fragmentFunction = [[lib newFunctionWithName:fs] autorelease];
    x.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    NSError *e = nil;
    id<MTLRenderPipelineState> p = [d newRenderPipelineStateWithDescriptor:x error:&e];
    if (!p) printf("no pipeline %s %s: %s\n", vs.UTF8String, fs.UTF8String, e.localizedDescription.UTF8String), exit(2);
    return p;
}
static id<MTLTexture> make(int w, int h, bool levels) {
    MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:w height:h mipmapped:levels];
    t.storageMode = MTLStorageModeShared, t.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget | MTLTextureUsagePixelFormatView;
    return [[d newTextureWithDescriptor:t] autorelease];
}
static void fill(id<MTLTexture> t, int level, int x, int y, int w, int h) {
    uint8_t *b = malloc(w * h * 4);
    for (int i = 0; i < w * h * 4; i++) b[i] = rand_r(&seed) >> 8;
    [t replaceRegion:MTLRegionMake2D(x, y, w, h) mipmapLevel:level withBytes:b bytesPerRow:w * 4], free(b);
}
static void fill_all(id<MTLTexture> t) {
    for (NSUInteger l = 0; l < t.mipmapLevelCount; l++) fill(t, (int)l, 0, 0, (int)MAX(t.width >> l, 1), (int)MAX(t.height >> l, 1));
}
static void draw(id<MTLCommandBuffer> cb, id<MTLTexture> to, id<MTLRenderPipelineState> p, id<MTLTexture> t) {
    MTLRenderPassDescriptor *r = [MTLRenderPassDescriptor renderPassDescriptor];
    r.colorAttachments[0].texture = to, r.colorAttachments[0].loadAction = MTLLoadActionClear, r.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> c = [cb renderCommandEncoderWithDescriptor:r];
    [c setRenderPipelineState:p], [c setFragmentTexture:t atIndex:0];
    if (p == vertex) [c setVertexTexture:t atIndex:0];
    [c drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3], [c endEncoding];
}
static void done(id<MTLCommandBuffer> cb, const char *what) {
    [cb commit], [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) printf("FAILED %s: %s\n", what, cb.error.localizedDescription.UTF8String), bad++;
}
static void same(const char *what, const void *v, size_t bytes) {
    if (ref) {
        const bool there = ref.length >= all.length + bytes;
        if (!there || memcmp(v, (const uint8_t *)ref.bytes + all.length, bytes)) printf("DIFFERENT %s\n", what), bad++;
    }
    [all appendBytes:v length:bytes];
}
static void look(const char *what, id<MTLTexture> t) { /* sampled by one stage, by both, and read by the CPU */
    static uint8_t v[SIDE * SIDE * 4];
    id<MTLRenderPipelineState> const ways[] = {plain, vertex, plain};
    for (int i = 0; i < 3; i++) @autoreleasepool {
        id<MTLCommandBuffer> cb = [q commandBuffer];
        draw(cb, target, ways[i], t), done(cb, what);
        [target getBytes:v bytesPerRow:SIDE * 4 fromRegion:MTLRegionMake2D(0, 0, SIDE, SIDE) mipmapLevel:0], same(what, v, sizeof(v));
    }
    [t getBytes:v bytesPerRow:SIDE * 4 fromRegion:MTLRegionMake2D(0, 0, SIDE, SIDE) mipmapLevel:0], same(what, v, sizeof(v));
}
int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0), setenv("MALUM_G77_APP", "1", 0);
    if (argc < 3) return printf("see the top of texture_clean.m\n"), 2;
    @autoreleasepool {
        NSError *e = nil;
        if (strcmp(argv[1], "-")) {
            NSBundle *b = [NSBundle bundleWithPath:@(argv[1])];
            if (![b loadAndReturnError:&e]) return printf("%s\n", e.description.UTF8String), 2;
            d = [[b.principalClass alloc] initWithAcceleratorPort:host_service()];
        } else d = MTLCreateSystemDefaultDevice();
        if (!(lib = [d newLibraryWithSource:src options:nil error:&e])) return printf("no library: %s\n", e.localizedDescription.UTF8String), 2;
        q = [d newCommandQueue], all = [NSMutableData new], ref = argc > 3 ? [[NSData dataWithContentsOfFile:@(argv[3])] retain] : nil;
        plain = make_pipe(@"v", @"f"), vertex = make_pipe(@"vt", @"f"), paint = make_pipe(@"v", @"paint");
        id<MTLComputePipelineState> k = [d newComputePipelineStateWithFunction:[[lib newFunctionWithName:@"k"] autorelease] error:&e], kr = [d newComputePipelineStateWithFunction:[[lib newFunctionWithName:@"kr"] autorelease] error:&e];
        target = [make(SIDE, SIDE, false) retain], buffer = [d newBufferWithLength:4096 options:MTLResourceStorageModeShared];
        static const char *const ways[] = {"new", "all pixels from the CPU", "some pixels", "one level", "some pixels, twice, and a level", "a blit from a buffer", "a blit from a texture", "a kernel", "a pass", "a pass, then some pixels", "new levels",
                                           "some pixels, through a view", "a pass in the same command buffer", "a kernel reads it", "some pixels, and nothing before"};
        for (int size = 0; size < 4; size++) for (int way = 0; way < 15; way++) @autoreleasepool {
            if (size == 3 && (way == 8 || way == 9 || way == 12)) continue; /* a target needs memory from the driver, and fails without */
            const int w = size == 1 ? 101 : 256, h = size == 1 ? 77 : 256;
            host_refuse = size == 3 ? 2 : 0; /* no memory from the driver: it starts in the program's own and moves later */
            host_texture = 1;
            id<MTLTexture> t = make(w, h, size < 2);
            host_refuse = host_texture = 0;
            char what[100];
            snprintf(what, sizeof(what), "%dx%d%s, %s", w, h, size < 2 ? ", levels" : size == 3 ? ", refused" : "", ways[way]);
            if (way != 14 && (way || size == 2)) fill_all(t);
            if (way < 14) look(what, t);
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLBlitCommandEncoder> b;
            id<MTLComputeCommandEncoder> c;
            switch (way) {
            case 1: fill_all(t); break;
            case 2: case 14: fill(t, 0, 13, 21, 40, 33); break;
            case 3: fill(t, size >= 2 ? 0 : 1, 0, 0, w / 2, h / 2); break;
            case 4: fill(t, 0, 1, 1, 9, 50), fill(t, 0, 5, 40, 70, 7), fill(t, size >= 2 ? 0 : 2, 0, 0, 20, 10); break;
            case 5: {
                id<MTLBuffer> from = [[d newBufferWithLength:1024 * 64 options:MTLResourceStorageModeShared] autorelease];
                for (int i = 0; i < 1024 * 64; i++) ((uint8_t *)from.contents)[i] = rand_r(&seed) >> 8;
                b = [cb blitCommandEncoder], [b copyFromBuffer:from sourceOffset:0 sourceBytesPerRow:1024 sourceBytesPerImage:1024 * 64 sourceSize:MTLSizeMake(90, 60, 1) toTexture:t destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(3, 4, 0)], [b endEncoding];
                break;
            }
            case 6: {
                id<MTLTexture> from = make(w, h, false);
                fill_all(from), b = [cb blitCommandEncoder];
                [b copyFromTexture:from sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(80, 70, 1) toTexture:t destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(8, 2, 0)], [b endEncoding];
                break;
            }
            case 7: c = [cb computeCommandEncoder], [c setComputePipelineState:k], [c setTexture:t atIndex:0], [c dispatchThreadgroups:MTLSizeMake(8, 7, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)], [c endEncoding]; break;
            case 8: case 9: draw(cb, t, paint, nil); break;
            case 10: if (size < 2) b = [cb blitCommandEncoder], [b generateMipmapsForTexture:t], [b endEncoding]; break;
            case 11: fill([[t newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm_sRGB] autorelease], 0, 4, 4, 60, 60); break;
            case 12: draw(cb, target, plain, t), draw(cb, t, paint, nil), draw(cb, target, plain, t); break;
            case 13: c = [cb computeCommandEncoder], [c setComputePipelineState:kr], [c setTexture:t atIndex:0], [c setBuffer:buffer offset:0 atIndex:0], [c dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)], [c endEncoding]; break;
            }
            done(cb, what);
            if (way == 9) fill(t, 0, 20, 20, 30, 30);
            look(what, t);
        }
        [all writeToFile:@(argv[2]) atomically:NO];
    }
    return printf("texture_clean: %s, %zu bytes compared\n", bad ? "FAILED" : "PASSED", all.length), bad != 0;
}
