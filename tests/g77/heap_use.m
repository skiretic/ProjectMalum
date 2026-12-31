/* SPDX-License-Identifier: MIT */
/* heap_use: draws that need much of the tiler's heap, and how the plug-in divides them among jobs (mfv9_heap.h).
 *   heap_use PLUGIN.bundle OUT [REFERENCE [SCENE ...]]     writes the pictures to OUT and compares them, bit for bit, with those of another run
 * The reference comes from a run with MALUM_HEAP=old. Other runs: MALUM_HEAP unset, =watch (stderr says what each job used) and =learn. On the
 * software GPU also with HOST_LARGEST=MiB or HOST_MEMORY=MiB (heaps are refused), G77_HEAP_MODEL=worst, G77_HEAP_SILENT=1.
 * The last five scenes need more than the old count gives them, so for the reference they are drawn in small parts: PARTS=1.
 * MAY_FAIL=1: draws that cannot be cut may be refused, but must say why. ROUNDS=n: each scene n times. */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#ifdef DEVICE
#include <IOKit/IOKitLib.h>
static mach_port_t host_service(void) { return IOServiceGetMatchingService(0, IOServiceMatching("IOAccelerator")); }
static unsigned long host_jobs(void) { return 0; }
#else
mach_port_t host_service(void);
unsigned long host_jobs(void);
#endif
@interface NSObject (Plugin)
- (id)initWithAcceleratorPort:(mach_port_t)port;
- (void)setPrimitiveRestartEnabled:(BOOL)on index:(NSUInteger)index; /* Metal's own, for OpenGL */
@end
enum { SIDE = 256 };
/* seven outputs of 16 bytes, as in the draw of SuperTuxKart that was refused; blending and the order of draws show in the picture */
static NSString *const src = @"#include <metal_stdlib>\nusing namespace metal;\n"
    "struct V{float4 at[[position]];float4 a,b,c,d,e,f,g;};struct T{float4 at[[position]];float4 c;};\n"
    "struct I{float2 p[[attribute(0)]];float2 move[[attribute(1)]];float4 c[[attribute(2)]];};\n"
    "static float r(uint n){n=(n^61u)^(n>>16);n*=9u;n^=n>>4;n*=0x27d4eb2du;n^=n>>15;return float(n&0xffffu)/65536.;}\n"
    "static V out(float2 p,float4 c){V o;o.at=float4(p,.5,1);o.a=c;o.b=c*.5;o.c=c*.25;o.d=c.yzxw;o.e=c.zxyw;o.f=1-c;o.g=c*c;return o;}\n"
    "vertex V many(I in[[stage_in]],uint n[[instance_id]]){return out(in.p*.05+in.move,in.c+float4(r(n)*.2));}\n"
    "vertex T mesh(uint i[[vertex_id]],constant float4 &q[[buffer(0)]],constant float4 &c[[buffer(1)]],constant uint &w[[buffer(2)]]){\n"
    " T o;float2 p=float2(i%w,i/w)/float(w-1);o.at=float4(q.xy+p*q.zw,.5,1);o.c=c*(.6+.4*r(i/7));return o;}\n"
    "struct P{float4 at[[position]];float4 c;float size[[point_size]];};\n"
    "vertex P points(uint i[[vertex_id]],uint n[[instance_id]]){P o;o.at=float4(r(i*2+n*977)*2-1,r(i*2+1+n*977)*2-1,.5,1);o.c=float4(r(i+5),r(i+9),r(i/3),.5);o.size=1;return o;}\n"
    /* a band that winds outwards, of triangles that all cover some pixels: one that is missing or turned around shows */
    "vertex T strip(uint i[[vertex_id]]){T o;float t=float(i/2)/6000.,k=(t+float(i&1)*.12)*.9,a=t*50.;o.at=float4(cos(a)*k,sin(a)*k,.5,1);o.c=float4(r(i),t,1-t*.2,.5);return o;}\n"
    "struct W{float4 at[[position]];float4 a,b,c,d,e,f,g;float size[[point_size]];};\n"
    "vertex W wide(uint i[[vertex_id]]){W o;float4 c=float4(r(i+5),r(i+9),r(i/3),.5);o.at=float4(r(i*2)*2-1,r(i*2+1)*2-1,.5,1);o.a=c;o.b=c*.5;o.c=c*.25;o.d=c.yzxw;o.e=c.zxyw;o.f=1-c;o.g=c*c;o.size=1;return o;}\n"
    "fragment float4 fw(W v[[stage_in]]){return float4((v.a+v.b+v.c+v.d+v.e+v.f*.1+v.g).xyz*.25,.5);}\n"
    "fragment float4 fv(V v[[stage_in]]){return float4((v.a+v.b+v.c+v.d+v.e+v.f*.1+v.g).xyz*.25,.5);}\n"
    "fragment float4 ft(T v[[stage_in]]){return v.c;}\n"
    "fragment float4 fp(P v[[stage_in]]){return v.c;}\n";
static id<MTLDevice> d;
static id<MTLCommandQueue> q;
static id<MTLLibrary> lib;
static bool deep; /* pipelines for a pass with depth */
static id<MTLRenderPipelineState> pipeline(NSString *v, NSString *f, int rate) {
    MTLRenderPipelineDescriptor *p = [[MTLRenderPipelineDescriptor new] autorelease];
    p.vertexFunction = [[lib newFunctionWithName:v] autorelease], p.fragmentFunction = [[lib newFunctionWithName:f] autorelease];
    if (deep) p.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
    MTLRenderPipelineColorAttachmentDescriptor *c = p.colorAttachments[0];
    c.pixelFormat = MTLPixelFormatRGBA8Unorm, c.blendingEnabled = YES;
    c.sourceRGBBlendFactor = c.sourceAlphaBlendFactor = MTLBlendFactorSourceAlpha, c.destinationRGBBlendFactor = c.destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    if (rate) {
        MTLVertexDescriptor *l = [MTLVertexDescriptor vertexDescriptor];
        l.attributes[0].format = MTLVertexFormatFloat2, l.attributes[0].bufferIndex = 0, l.layouts[0].stride = 8;
        l.attributes[1].format = MTLVertexFormatFloat2, l.attributes[1].bufferIndex = 1;
        l.attributes[2].format = MTLVertexFormatFloat4, l.attributes[2].bufferIndex = 1, l.attributes[2].offset = 8;
        l.layouts[1].stride = 24, l.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance, l.layouts[1].stepRate = (NSUInteger)rate;
        p.vertexDescriptor = l;
    }
    NSError *e = nil;
    id<MTLRenderPipelineState> s = [d newRenderPipelineStateWithDescriptor:p error:&e];
    if (!s) printf("no pipeline %s: %s\n", v.UTF8String, e.description.UTF8String), exit(2);
    return s;
}
static id<MTLBuffer> buffer(size_t n) { return [d newBufferWithLength:n options:MTLResourceStorageModeShared]; }
static uint32_t seed = 1;
static uint32_t next(void) { return seed = seed * 1664525u + 1013904223u, seed >> 8; }
static float unit(void) { return (float)(next() & 0xffff) / 65536; }

static id<MTLBuffer> corners, places, indices16, grid, shuffled, ordered;
static id<MTLRenderPipelineState> many, slow, mesh, points, strip, deep_mesh, deep_points, deep_wide;
static id<MTLBuffer> hidden, hidden_grid; /* private: the CPU can't read them */
static id<MTLDepthStencilState> nearer;
enum { RANDOM = 300000, WIDE = 90000, GRIDS = 15 };
enum { CORNERS = 180, INDICES = 606, INSTANCES = 504, W = 60, GRID = (W - 1) * (W - 1) * 6 };
static void prepare(void) {
    corners = buffer(CORNERS * 8), places = buffer(4096 * 24), indices16 = buffer(INDICES * 2), grid = buffer(GRID * 2), shuffled = buffer(400000 * 2), ordered = buffer(30000 * 2);
    float *f = corners.contents;
    for (int i = 0; i < CORNERS * 2; i++) f[i] = unit() * 2 - 1;
    f = places.contents;
    for (int i = 0; i < 4096; i++, f += 6) f[0] = unit() * 1.8f - .9f, f[1] = unit() * 1.8f - .9f, f[2] = unit(), f[3] = unit(), f[4] = unit(), f[5] = 1;
    uint16_t *x = indices16.contents;
    for (int i = 0; i < INDICES; i++) x[i] = (uint16_t)(i % 3 ? next() % CORNERS : i * CORNERS / INDICES);
    x = grid.contents;
    for (int j = 0; j < W - 1; j++) for (int i = 0; i < W - 1; i++) { const int o = j * W + i, k[6] = {0, 1, W, 1, W + 1, W}; for (int c = 0; c < 6; c++) *x++ = (uint16_t)(o + k[c]); }
    x = shuffled.contents;
    for (int i = 0; i < 400000; i++) x[i] = (uint16_t)next();
    x = ordered.contents;
    for (int i = 0; i < 30000; i++) x[i] = (uint16_t)(i % 5999 == 5998 ? 0xffff : i % 5999); /* a strip that begins again at an odd place */
    many = pipeline(@"many", @"fv", 1), slow = pipeline(@"many", @"fv", 3), mesh = pipeline(@"mesh", @"ft", 0), points = pipeline(@"points", @"fp", 0), strip = pipeline(@"strip", @"ft", 0);
    deep = true, deep_mesh = pipeline(@"mesh", @"ft", 0), deep_points = pipeline(@"points", @"fp", 0), deep_wide = pipeline(@"wide", @"fw", 0);
    MTLDepthStencilDescriptor *z = [[MTLDepthStencilDescriptor new] autorelease];
    z.depthCompareFunction = MTLCompareFunctionLessEqual, z.depthWriteEnabled = YES, nearer = [d newDepthStencilStateWithDescriptor:z];
    hidden = [d newBufferWithLength:RANDOM * 2 options:MTLResourceStorageModePrivate], hidden_grid = [d newBufferWithLength:GRIDS * GRID * 2 options:MTLResourceStorageModePrivate];
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
    [b copyFromBuffer:shuffled sourceOffset:0 toBuffer:hidden destinationOffset:0 size:RANDOM * 2];
    for (int i = 0; i < GRIDS; i++) [b copyFromBuffer:grid sourceOffset:0 toBuffer:hidden_grid destinationOffset:(NSUInteger)i * GRID * 2 size:GRID * 2];
    [b endEncoding], [cb commit], [cb waitUntilCompleted];
}
static void indexed(id<MTLRenderCommandEncoder> e, MTLPrimitiveType kind, id<MTLBuffer> x, NSUInteger first, NSUInteger n) {
    const NSUInteger part = getenv("PARTS") ? 3000 : n;
    for (NSUInteger at = 0; at < n; at += part)
        [e drawIndexedPrimitives:kind indexCount:MIN(part, n - at) indexType:MTLIndexTypeUInt16 indexBuffer:x indexBufferOffset:(first + at) * 2];
}
static void near_mesh(id<MTLRenderCommandEncoder> e, double z, float at) { /* what comes later is behind it, or before it */
    const uint32_t w = W;
    const float q4[4] = {at, at, .8f, .8f}, c[4] = {1, .5f, .25f, .5f};
    [e setViewport:(MTLViewport){0, 0, SIDE, SIDE, 0, z}], [e setRenderPipelineState:deep_mesh];
    [e setVertexBytes:&w length:4 atIndex:2], [e setVertexBytes:q4 length:16 atIndex:0], [e setVertexBytes:c length:16 atIndex:1];
    [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:GRID indexType:MTLIndexTypeUInt16 indexBuffer:grid indexBufferOffset:0];
    [e setViewport:(MTLViewport){0, 0, SIDE, SIDE, 0, 1}];
}
static void instanced(id<MTLRenderCommandEncoder> e, id<MTLRenderPipelineState> p, NSUInteger n, NSUInteger first) {
    [e setRenderPipelineState:p], [e setVertexBuffer:corners offset:0 atIndex:0], [e setVertexBuffer:places offset:0 atIndex:1];
    [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:INDICES indexType:MTLIndexTypeUInt16 indexBuffer:indices16 indexBufferOffset:0 instanceCount:n baseVertex:0 baseInstance:first];
}
static void meshes(id<MTLRenderCommandEncoder> e, int n, float size) {
    [e setRenderPipelineState:mesh];
    const uint32_t w = W;
    [e setVertexBytes:&w length:4 atIndex:2];
    for (int i = 0; i < n; i++) {
        const float at[4] = {(i * 37 % 100) / 50.f - 1, (i * 61 % 100) / 50.f - 1, size, size}, c[4] = {i % 7 / 6.f, i % 11 / 10.f, i % 13 / 12.f, .5f};
        [e setVertexBytes:at length:16 atIndex:0], [e setVertexBytes:c length:16 atIndex:1];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:GRID indexType:MTLIndexTypeUInt16 indexBuffer:grid indexBufferOffset:0];
    }
}
static const char *const scenes[] = {"kart", "pass", "points", "shuffled", "strip", "linestrip", "between", "slowstep", "indexstrip", "restartlist", "random", "private", "wide", "hiddengrid", "sharing"};
enum { SCENES = 15, CUTS = 7 /* the draws of those before can be cut */, DEEP = 10 /* and of those from here on, which have depth */ };
static void draw(int s, id<MTLRenderCommandEncoder> e) {
    if (s >= DEEP) [e setDepthStencilState:nearer], near_mesh(e, .4, -.9f);
    switch (s) {
    case 10: [e setRenderPipelineState:deep_points], indexed(e, MTLPrimitiveTypePoint, shuffled, 0, RANDOM), near_mesh(e, .3, 0); break;
    case 11: [e setRenderPipelineState:deep_points], indexed(e, MTLPrimitiveTypePoint, hidden, 0, RANDOM), near_mesh(e, .3, 0); break;
    case 12: [e setRenderPipelineState:deep_wide], indexed(e, MTLPrimitiveTypePoint, hidden, 0, WIDE), near_mesh(e, .3, 0); break;
    case 14: /* each has enough in a job of its own, but not all in one, which they count for. As many failed jobs would turn the GPU off */
        [e setRenderPipelineState:deep_points];
        for (int i = 0; i < 5; i++) indexed(e, MTLPrimitiveTypePoint, hidden, (NSUInteger)i * 30000, 180000);
        near_mesh(e, .3, 0); break;
    case 13: { /* in good order: tried once, and never counted high */
        const float at[4] = {-.5f, -.5f, 1.4f, 1.4f}, c[4] = {.2f, .9f, .4f, .5f};
        [e setRenderPipelineState:deep_mesh], [e setVertexBytes:at length:16 atIndex:0], [e setVertexBytes:c length:16 atIndex:1];
        indexed(e, MTLPrimitiveTypeTriangle, hidden_grid, 0, GRIDS * GRID), near_mesh(e, .3, 0); break;
    }
    case 0: instanced(e, many, INSTANCES, 3); break; /* 606 indices, 504 instances */
    case 1: /* 377 draws as in a picture of the game, 288 MB by the old count */
        for (int i = 0; i < 29; i++) meshes(e, 10, .3f), instanced(e, many, 6, (NSUInteger)i), instanced(e, many, 2, 9), instanced(e, many, 1, 99);
        break;
    case 2: [e setRenderPipelineState:points], [e drawPrimitives:MTLPrimitiveTypePoint vertexStart:5 vertexCount:400000]; break;
    case 3: [e setRenderPipelineState:points], [e drawIndexedPrimitives:MTLPrimitiveTypePoint indexCount:400000 indexType:MTLIndexTypeUInt16 indexBuffer:shuffled indexBufferOffset:0]; break;
    case 4: [e setRenderPipelineState:strip], [e setCullMode:MTLCullModeFront], [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:12001]; break;
    case 5: [e setRenderPipelineState:strip], [e drawPrimitives:MTLPrimitiveTypeLineStrip vertexStart:1 vertexCount:12001]; break;
    case 6: meshes(e, 7, 1), instanced(e, many, INSTANCES, 0), meshes(e, 9, .7f); break;
    case 7: instanced(e, slow, INSTANCES, 0); break;
    case 9: /* triangles that an index begins again, after a number that is no multiple of 3 */
        [(id)e setPrimitiveRestartEnabled:YES index:0xffff];
        [e setRenderPipelineState:strip], [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:29997 indexType:MTLIndexTypeUInt16 indexBuffer:ordered indexBufferOffset:2]; /* or the cut would be at a good place by chance */
        break;
    case 8: [e setRenderPipelineState:strip], [e setCullMode:MTLCullModeFront], [e drawIndexedPrimitives:MTLPrimitiveTypeTriangleStrip indexCount:30000 indexType:MTLIndexTypeUInt16 indexBuffer:ordered indexBufferOffset:0]; break;
    }
}
int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0), setenv("MALUM_G77_APP", "1", 0);
    if (argc < 3) return puts("heap_use PLUGIN.bundle OUT [REFERENCE [SCENE ...]]"), 2;
    int bad = 0;
    @autoreleasepool {
        NSBundle *b = [NSBundle bundleWithPath:@(argv[1])];
        d = [b load] ? [[b.principalClass alloc] initWithAcceleratorPort:host_service()] : nil;
        if (!d) return puts("no plug-in"), 2;
        NSError *e = nil;
        lib = [d newLibraryWithSource:src options:nil error:&e], q = [d newCommandQueue];
        if (!lib) return printf("no library: %s\n", e.description.UTF8String), 2;
        prepare();
        const size_t bytes = SIDE * SIDE * 4;
        NSMutableData *all = [NSMutableData dataWithLength:bytes * SCENES];
        NSData *ref = argc > 3 && strcmp(argv[3], "-") ? [NSData dataWithContentsOfFile:@(argv[3])] : nil;
        if (argc > 3 && strcmp(argv[3], "-") && ref.length != all.length) return puts("no reference"), 2;
        const int rounds = getenv("ROUNDS") ? atoi(getenv("ROUNDS")) : 1, may = getenv("MAY_FAIL") != NULL;
        for (int s = 0; s < SCENES; s++) {
            int wanted = argc < 5;
            for (int i = 4; i < argc; i++) wanted |= !strcmp(argv[i], scenes[s]);
            if (!wanted) continue;
            MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:SIDE height:SIDE mipmapped:NO];
            t.usage = MTLTextureUsageRenderTarget, t.storageMode = MTLStorageModeShared;
            id<MTLTexture> to = [d newTextureWithDescriptor:t];
            uint32_t wrong = 0, failed = 0, pictures = 0;
            NSString *why = nil;
            const unsigned long before = host_jobs();
            unsigned long last = 0;
            for (int r = 0; r < rounds; r++) @autoreleasepool {
                last = host_jobs();
                id<MTLCommandBuffer> cb = [q commandBuffer];
                MTLRenderPassDescriptor *p = [MTLRenderPassDescriptor renderPassDescriptor];
                p.colorAttachments[0].texture = to, p.colorAttachments[0].loadAction = MTLLoadActionClear, p.colorAttachments[0].storeAction = MTLStoreActionStore;
                p.colorAttachments[0].clearColor = MTLClearColorMake(.1, .2, .3, 1);
                if (s >= DEEP) {
                    MTLTextureDescriptor *z = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:SIDE height:SIDE mipmapped:NO];
                    z.usage = MTLTextureUsageRenderTarget, z.storageMode = MTLStorageModePrivate;
                    p.depthAttachment.texture = [[d newTextureWithDescriptor:z] autorelease], p.depthAttachment.loadAction = MTLLoadActionClear, p.depthAttachment.storeAction = MTLStoreActionDontCare, p.depthAttachment.clearDepth = 1;
                }
                id<MTLRenderCommandEncoder> c = [cb renderCommandEncoderWithDescriptor:p];
                draw(s, c), [c endEncoding], [cb commit], [cb waitUntilCompleted];
                if (cb.status != MTLCommandBufferStatusCompleted) { failed++, why = [cb.error.localizedDescription retain]; continue; }
                uint8_t *at = (uint8_t *)all.mutableBytes + bytes * s;
                [to getBytes:at bytesPerRow:SIDE * 4 fromRegion:MTLRegionMake2D(0, 0, SIDE, SIDE) mipmapLevel:0];
                uint32_t w = 0;
                for (size_t i = 0; ref && i < bytes; i += 4) w += memcmp(at + i, (const uint8_t *)ref.bytes + bytes * s + i, 4) != 0;
                wrong += w, pictures += w != 0;
            }
            const int excused = may && s >= CUTS && s < DEEP && [why containsString:@"cannot be cut"], fault = pictures || (failed && !excused);
            bad += fault;
            printf("%s %-10s %3lu jobs in the last picture, %lu in %d, %u pictures wrong (%u pixels), %u failed%s%s\n", fault ? "FAIL" : failed ? "said" : "ok  ", scenes[s], host_jobs() - last, host_jobs() - before, rounds, pictures, wrong, failed, why ? ": " : "", why ? why.UTF8String : "");
        }
        [all writeToFile:@(argv[2]) atomically:YES];
    }
    printf("heap_use: %s, %d scenes bad\n", bad ? "FAILED" : "PASSED", bad);
    return bad != 0;
}
