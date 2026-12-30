/* SPDX-License-Identifier: MIT */
/* split_queue: passes that use more buffers than one job can name run as several jobs, which stay queued while the encoder and the CPU
 * go on. Each draw has its own vertices, constants and texture, blends over what is there, and goes by depth and stencil that
 * earlier draws have left: a job that starts from the wrong color, depth or stencil, or memory that is used again too early, changes the picture.
 *   split_queue PLUGIN.bundle|- OUT     writes all pictures to OUT; compare the files of two plug-ins, and of one with G77_LATE=5 and without
 *   plain     one pass, read after it          reuse     the buffers get other contents as soon as the command buffer is done
 *   let go    the buffers are released right after the commit, and new ones take their place
 *   chain     three command buffers, unwaited: drawn, sampled, copied
 *   samples   4 samples, resolved              in rows   the target is memory of a buffer
 *   host      memory of the program, not copied by it, with other contents after each command buffer
 *   counted   visibility results               stores    a fragment shader writes a buffer that the next pass's vertices come from
 *   dropped   a command buffer that is never committed, and one encoder after it
 *   threads   four threads with a queue each */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <mach/mach.h>
#include <pthread.h>
#include <sys/mman.h>
#ifdef DEVICE
#include <IOKit/IOKitLib.h>
static mach_port_t host_service(void) { return IOServiceGetMatchingService(0, IOServiceMatching("IOAccelerator")); }
#else
mach_port_t host_service(void);
#endif
@interface NSObject (Plugin)
- (id)initWithAcceleratorPort:(mach_port_t)port;
@end
enum { SIDE = 128, DRAWS = 150, PAGE = 16384 };
static NSString *const src = @"#include <metal_stdlib>\nusing namespace metal;\n"
    "struct C{float4 color; float4 place;};struct V{float4 at[[position]];float2 uv;};\n"
    "vertex V v(uint i[[vertex_id]],device const packed_float2 *p[[buffer(0)]],constant C &c[[buffer(1)]]){V o;o.at=float4(p[i]*c.place.w+c.place.xy,c.place.z,1);o.uv=p[i]+0.5;return o;}\n"
    "fragment float4 f(V in[[stage_in]],constant C &c[[buffer(1)]],texture2d<float> t[[texture(0)]]){constexpr sampler s(filter::nearest);return c.color*t.sample(s,in.uv);}\n"
    "fragment float4 w(V in[[stage_in]],constant C &c[[buffer(1)]],texture2d<float> t[[texture(0)]],device float *out[[buffer(2)]]){constexpr sampler s(filter::nearest);\n"
    " uint2 q=uint2(in.at.xy);if(q.y==64&&q.x<6)out[q.x]=(q.x==2||q.x==5)?0.7:-0.7;return c.color*t.sample(s,in.uv);}\n";
struct constants { float color[4], place[4]; };
static id<MTLDevice> d;
static id<MTLRenderPipelineState> plain[2], plain4;
static id<MTLDepthStencilState> state[3];
static FILE *file;
static int bad;

static float chance(unsigned *seed) { return (float)(rand_r(seed) % 1000) / 1000.f; }
static id<MTLRenderPipelineState> pipeline(id<MTLLibrary> l, NSString *f, int samples) {
    MTLRenderPipelineDescriptor *p = [[[MTLRenderPipelineDescriptor alloc] init] autorelease];
    NSError *e = nil;
    p.vertexFunction = [[l newFunctionWithName:@"v"] autorelease], p.fragmentFunction = [[l newFunctionWithName:f] autorelease];
    p.rasterSampleCount = samples;
    p.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm, p.colorAttachments[0].blendingEnabled = YES;
    p.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha, p.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    p.depthAttachmentPixelFormat = p.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
    id<MTLRenderPipelineState> r = [d newRenderPipelineStateWithDescriptor:p error:&e];
    if (!r) printf("no pipeline %s: %s\n", f.UTF8String, e.localizedDescription.UTF8String);
    return r;
}
static id<MTLTexture> texture(MTLPixelFormat f, int side, int samples, MTLStorageMode mode, MTLTextureUsage use) {
    MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f width:side height:side mipmapped:NO];
    if (samples > 1) t.textureType = MTLTextureType2DMultisample, t.sampleCount = samples;
    t.storageMode = mode, t.usage = use;
    return [[d newTextureWithDescriptor:t] autorelease];
}
/* what the draws of one picture use */
struct things { id<MTLBuffer> points[DRAWS], numbers[DRAWS]; id<MTLTexture> picture[DRAWS]; void *memory; int host; };
static void fill(struct things *t, unsigned seed) {
    for (int i = 0; i < DRAWS; i++) {
        float *p = t->points[i].contents;
        const float turn = chance(&seed) * 6.28f;
        for (int k = 0; k < 3; k++) p[2 * k] = .5f * cosf(turn + k * 2.09f), p[2 * k + 1] = .5f * sinf(turn + k * 2.09f);
        *(struct constants *)t->numbers[i].contents = (struct constants){{chance(&seed), chance(&seed), chance(&seed), .3f + .7f * chance(&seed)},
            {1.6f * chance(&seed) - .8f, 1.6f * chance(&seed) - .8f, chance(&seed), .3f + chance(&seed)}};
        uint32_t c[16];
        for (int k = 0; k < 16; k++) c[k] = 0xff000000u | (uint32_t)rand_r(&seed);
        [t->picture[i] replaceRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:0 withBytes:c bytesPerRow:16];
    }
}
static struct things *make(unsigned seed, int host) {
    struct things *t = calloc(1, sizeof(*t));
    t->host = host;
    if (host) t->memory = mmap(NULL, 2 * DRAWS * PAGE, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    for (int i = 0; i < DRAWS; i++) {
        t->points[i] = host ? [d newBufferWithBytesNoCopy:(char *)t->memory + 2 * i * PAGE length:PAGE options:0 deallocator:nil] : [d newBufferWithLength:4096 options:0];
        t->numbers[i] = host ? [d newBufferWithBytesNoCopy:(char *)t->memory + (2 * i + 1) * PAGE length:PAGE options:0 deallocator:nil] : [d newBufferWithLength:4096 options:0];
        t->picture[i] = [texture(MTLPixelFormatRGBA8Unorm, 4, 1, MTLStorageModeShared, MTLTextureUsageShaderRead) retain];
    }
    fill(t, seed);
    return t;
}
static void let_go(struct things *t) {
    for (int i = 0; i < DRAWS; i++) [t->points[i] release], [t->numbers[i] release], [t->picture[i] release];
    free(t); /* the program's memory stays: a buffer may still be in use */
}
static id<MTLTexture> target(void) { return texture(MTLPixelFormatBGRA8Unorm, SIDE, 1, MTLStorageModeShared, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead); }
struct how { int samples, stores; id<MTLBuffer> counts, out, points; id<MTLTexture> first; };
static void draw(id<MTLCommandBuffer> cb, id<MTLTexture> to, struct things *t, struct how h) {
    MTLRenderPassDescriptor *p = [MTLRenderPassDescriptor renderPassDescriptor];
    const int n = h.samples ? 4 : 1;
    id<MTLTexture> z = texture(MTLPixelFormatDepth32Float_Stencil8, SIDE, n, MTLStorageModePrivate, MTLTextureUsageRenderTarget);
    p.colorAttachments[0].texture = h.samples ? texture(MTLPixelFormatBGRA8Unorm, SIDE, 4, MTLStorageModePrivate, MTLTextureUsageRenderTarget) : to;
    if (h.samples) p.colorAttachments[0].resolveTexture = to;
    p.colorAttachments[0].storeAction = h.samples ? MTLStoreActionMultisampleResolve : MTLStoreActionStore;
    p.colorAttachments[0].loadAction = MTLLoadActionClear, p.colorAttachments[0].clearColor = MTLClearColorMake(.1, .2, .3, 1);
    p.depthAttachment.texture = p.stencilAttachment.texture = z;
    p.depthAttachment.loadAction = p.stencilAttachment.loadAction = MTLLoadActionClear;
    p.depthAttachment.storeAction = p.stencilAttachment.storeAction = MTLStoreActionDontCare;
    p.depthAttachment.clearDepth = 1;
    p.visibilityResultBuffer = h.counts;
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:p];
    for (int i = 0; i < DRAWS; i++) {
        [e setRenderPipelineState:h.samples ? plain4 : plain[h.stores && i == DRAWS - 20]];
        [e setDepthStencilState:state[i % 3]];
        [e setStencilReferenceValue:i % 3 == 2 ? 2 : 0];
        if (h.counts) [e setVisibilityResultMode:MTLVisibilityResultModeCounting offset:8 * i];
        [e setVertexBuffer:!i && h.points ? h.points : t->points[i] offset:0 atIndex:0];
        [e setVertexBuffer:t->numbers[i] offset:0 atIndex:1];
        if (h.out) [e setFragmentBuffer:h.out offset:0 atIndex:2];
        if (i % 7) [e setFragmentBuffer:t->numbers[i] offset:0 atIndex:1];
        else [e setFragmentBytes:t->numbers[i].contents length:sizeof(struct constants) atIndex:1];
        [e setFragmentTexture:!i && h.first ? h.first : t->picture[i] atIndex:0];
        [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    }
    [e endEncoding];
}
static void done(id<MTLCommandBuffer> cb, const char *what) {
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) bad++, printf("FAIL %s: %s\n", what, cb.error.localizedDescription.UTF8String);
}
static uint64_t hash(const void *p, size_t n) { uint64_t h = 14695981039346656037ull; for (size_t i = 0; i < n; i++) h = (h ^ ((const uint8_t *)p)[i]) * 1099511628211ull; return h; }
static void keep(const char *what, const void *bytes, size_t n) {
    static pthread_mutex_t l = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&l), fwrite(bytes, 1, n, file), printf("%-10s %016llx\n", what, hash(bytes, n)), pthread_mutex_unlock(&l);
}
static void picture(const char *what, id<MTLTexture> t) {
    static _Thread_local uint32_t v[SIDE * SIDE];
    [t getBytes:v bytesPerRow:SIDE * 4 fromRegion:MTLRegionMake2D(0, 0, SIDE, SIDE) mipmapLevel:0], keep(what, v, sizeof(v));
}
static uint64_t of_thread[4];
static void *thread(void *number) {
    static _Thread_local uint32_t v[SIDE * SIDE];
    id<MTLCommandQueue> q = [d newCommandQueue];
    struct things *t = make(100 + (unsigned)(intptr_t)number, 0);
    for (int r = 0; r < 4; r++) @autoreleasepool {
        id<MTLTexture> to = target();
        id<MTLCommandBuffer> cb = [q commandBuffer];
        fill(t, 100 + 10 * r + (unsigned)(intptr_t)number), draw(cb, to, t, (struct how){0}), [cb commit], done(cb, "threads");
        [to getBytes:v bytesPerRow:SIDE * 4 fromRegion:MTLRegionMake2D(0, 0, SIDE, SIDE) mipmapLevel:0];
        of_thread[(intptr_t)number] = of_thread[(intptr_t)number] * 31 + hash(v, sizeof(v));
    }
    let_go(t), [q release];
    return NULL;
}
int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0), setenv("MALUM_G77_APP", "1", 0);
    if (argc != 3 || !(file = fopen(argv[2], "wb"))) return printf("see the top of split_queue.m\n"), 2;
    @autoreleasepool {
        if (strcmp(argv[1], "-")) {
            NSBundle *b = [NSBundle bundleWithPath:@(argv[1])];
            NSError *e = nil;
            if (![b loadAndReturnError:&e]) return printf("%s\n", e.description.UTF8String), 2;
            d = [[b.principalClass alloc] initWithAcceleratorPort:host_service()];
        } else d = MTLCreateSystemDefaultDevice();
        NSError *e = nil;
        id<MTLLibrary> l = [d newLibraryWithSource:src options:nil error:&e];
        if (!l) return printf("no library: %s\n", e.localizedDescription.UTF8String), 2;
        plain[0] = pipeline(l, @"f", 1), plain[1] = pipeline(l, @"w", 1), plain4 = pipeline(l, @"f", 4);
        if (!plain[0] || !plain4) return 2;
        for (int i = 0; i < 3; i++) { /* by depth; counts in stencil; where stencil has counted to 2 */
            MTLDepthStencilDescriptor *s = [[[MTLDepthStencilDescriptor alloc] init] autorelease];
            s.depthCompareFunction = i ? MTLCompareFunctionAlways : MTLCompareFunctionLessEqual, s.depthWriteEnabled = !i;
            s.frontFaceStencil.stencilCompareFunction = i == 2 ? MTLCompareFunctionLessEqual : MTLCompareFunctionAlways;
            s.frontFaceStencil.depthStencilPassOperation = i == 1 ? MTLStencilOperationIncrementClamp : MTLStencilOperationKeep;
            s.backFaceStencil = s.frontFaceStencil;
            state[i] = [d newDepthStencilStateWithDescriptor:s];
        }
        id<MTLCommandQueue> q = [d newCommandQueue];
        struct things *t = make(1, 0);
        const struct how simple = {0};
        for (int r = 0; r < 3; r++) @autoreleasepool {
            id<MTLTexture> to = target();
            id<MTLCommandBuffer> cb = [q commandBuffer];
            draw(cb, to, t, simple), [cb commit], done(cb, "plain"), picture(r ? "reuse" : "plain", to), fill(t, 2 + r);
        }
        @autoreleasepool {
            id<MTLTexture> to[3];
            id<MTLCommandBuffer> cb[3];
            for (int i = 0; i < 3; i++) {
                struct things *own = make(20 + i, 0);
                to[i] = target(), cb[i] = [q commandBuffer], draw(cb[i], to[i], own, simple), [cb[i] commit], let_go(own);
            }
            for (int i = 0; i < 3; i++) done(cb[i], "let go"), picture("let go", to[i]);
        }
        @autoreleasepool {
            id<MTLTexture> a = target(), b = target();
            id<MTLBuffer> out = [[d newBufferWithLength:SIDE * SIDE * 4 options:0] autorelease];
            struct things *other = make(31, 0);
            id<MTLCommandBuffer> x = [q commandBuffer], y = [q commandBuffer], z = [q commandBuffer];
            draw(x, a, t, simple), [x commit], draw(y, b, other, (struct how){.first = a}), [y commit];
            id<MTLBlitCommandEncoder> c = [z blitCommandEncoder];
            [c copyFromTexture:b sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(SIDE, SIDE, 1) toBuffer:out destinationOffset:0 destinationBytesPerRow:SIDE * 4 destinationBytesPerImage:SIDE * SIDE * 4];
            [c endEncoding], [z commit], done(z, "chain"), keep("chain", out.contents, SIDE * SIDE * 4), let_go(other);
        }
        @autoreleasepool {
            id<MTLTexture> to = target();
            id<MTLCommandBuffer> cb = [q commandBuffer];
            draw(cb, to, t, (struct how){.samples = 4}), [cb commit], done(cb, "samples"), picture("samples", to);
        }
        @autoreleasepool {
            id<MTLBuffer> rows = [[d newBufferWithLength:SIDE * SIDE * 4 options:0] autorelease];
            MTLTextureDescriptor *f = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:SIDE height:SIDE mipmapped:NO];
            f.usage = MTLTextureUsageRenderTarget, f.storageMode = MTLStorageModeShared;
            id<MTLTexture> to = [[rows newTextureWithDescriptor:f offset:0 bytesPerRow:SIDE * 4] autorelease];
            id<MTLCommandBuffer> cb = [q commandBuffer];
            draw(cb, to, t, simple), [cb commit], done(cb, "in rows"), keep("in rows", rows.contents, SIDE * SIDE * 4);
        }
        struct things *host = make(40, 1);
        for (int r = 0; r < 3; r++) @autoreleasepool {
            id<MTLTexture> to = target();
            id<MTLCommandBuffer> cb = [q commandBuffer];
            draw(cb, to, host, simple), [cb commit], done(cb, "host"), picture("host", to), fill(host, 41 + r);
        }
        @autoreleasepool {
            id<MTLBuffer> counts = [[d newBufferWithLength:8 * DRAWS options:0] autorelease];
            id<MTLTexture> to = target();
            id<MTLCommandBuffer> cb = [q commandBuffer];
            draw(cb, to, t, (struct how){.counts = counts}), [cb commit], done(cb, "counted"), picture("counted", to), keep("counts", counts.contents, 8 * DRAWS);
        }
        if (!plain[1]) puts("stores     SKIPPED: the plug-in does not take the shader");
        else @autoreleasepool {
            id<MTLBuffer> out = [[d newBufferWithLength:4096 options:0] autorelease];
            memset(out.contents, 0, 4096);
            id<MTLTexture> a = target(), b = target();
            id<MTLCommandBuffer> cb = [q commandBuffer];
            draw(cb, a, t, (struct how){.stores = 1, .out = out}), draw(cb, b, t, (struct how){.points = out}), [cb commit], done(cb, "stores");
            picture("stores", a), picture("stores", b), keep("stored", out.contents, 24);
        }
        @autoreleasepool {
            id<MTLTexture> to = target();
            id<MTLCommandBuffer> never = [q commandBuffer], cb = [q commandBuffer];
            draw(never, to, t, simple), draw(cb, to, t, simple), [cb commit], done(cb, "dropped"), picture("dropped", to);
        }
        pthread_t th[4];
        for (intptr_t i = 0; i < 4; i++) pthread_create(&th[i], NULL, thread, (void *)i);
        for (int i = 0; i < 4; i++) pthread_join(th[i], NULL);
        keep("threads", of_thread, sizeof(of_thread));
    }
    fclose(file);
    return printf("split_queue: %s\n", bad ? "FAILED" : "all completed"), bad != 0;
}
