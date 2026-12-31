/* SPDX-License-Identifier: MIT */
/* buffer_end: draws whose last vertex is the last one that fits into its buffer.
 *   buffer_end PLUGIN.bundle [fetched|pointer|constants]
 * The hardware shades vertices in groups of four neighbouring numbers, so it also reads up to three vertices behind the last one, and behind the buffer
 * there is no memory. Such a job must not fail, and its picture must be right. The software GPU reads the same way (G77_GROUPS=0: it doesn't). */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <sys/mman.h>
mach_port_t host_service(void);
unsigned long long host_failed(void);
@interface NSObject (Plugin)
- (id)initWithAcceleratorPort:(mach_port_t)port;
@end
enum { SIDE = 32, LENGTH = 256 * 1024 };
struct vertex { float p[4], a[2], b[2], c[4]; }; /* 48 bytes, as Core Animation's */
static NSString *const src = @"#include <metal_stdlib>\nusing namespace metal;\n"
    "struct I{float4 p[[attribute(0)]];float2 a[[attribute(1)]];float2 b[[attribute(2)]];float4 c[[attribute(3)]];};\n"
    "struct M{packed_float4 p;packed_float2 a,b;packed_float4 c;};struct V{float4 p[[position]];float4 c;};\n"
    "vertex V fetched(I i[[stage_in]]){return {i.p,i.c+float4(i.a,i.b)};}\n"
    "vertex V pointer(uint i[[vertex_id]],device const M *m[[buffer(0)]]){return {float4(m[i].p),float4(m[i].c)+float4(float2(m[i].a),float2(m[i].b))};}\n"
    "vertex V constants(uint i[[vertex_id]],constant M *m[[buffer(0)]]){return {float4(m[i].p),float4(m[i].c)+float4(float2(m[i].a),float2(m[i].b))};}\n"
    "fragment float4 f(V v[[stage_in]]){return v.c;}\n";
int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0), setenv("MALUM_G77_APP", "1", 1);
    @autoreleasepool {
        NSBundle *bundle = argc > 1 ? [NSBundle bundleWithPath:@(argv[1])] : nil;
        id<MTLDevice> d = [bundle load] ? [[bundle.principalClass alloc] initWithAcceleratorPort:host_service()] : nil;
        NSError *e = nil;
        id<MTLLibrary> l = [d newLibraryWithSource:src options:nil error:&e];
        if (!l) return printf("no library: %s\n", e.description.UTF8String), 2;
        id<MTLCommandQueue> q = [d newCommandQueue];
        int bad = 0, cases = 0;
        for (NSString *name in @[ @"fetched", @"pointer", @"constants" ]) {
            if (argc > 2 && ![name isEqual:@(argv[2])]) continue;
            MTLRenderPipelineDescriptor *p = [MTLRenderPipelineDescriptor new];
            p.vertexFunction = [l newFunctionWithName:name], p.fragmentFunction = [l newFunctionWithName:@"f"], p.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
            if ([name isEqual:@"fetched"]) {
                MTLVertexDescriptor *v = [MTLVertexDescriptor vertexDescriptor];
                const int at[] = {0, 16, 24, 32};
                for (int i = 0; i < 4; i++) v.attributes[i].format = i % 3 ? MTLVertexFormatFloat2 : MTLVertexFormatFloat4, v.attributes[i].offset = at[i], v.attributes[i].bufferIndex = 0;
                v.layouts[0].stride = 48, p.vertexDescriptor = v;
            }
            id<MTLRenderPipelineState> s = [d newRenderPipelineStateWithDescriptor:p error:&e];
            if (!s) { printf("%s: %s\n", name.UTF8String, e.description.UTF8String), bad++; continue; }
            for (int own = 0; own < 2; own++)                 /* the plug-in's memory, or the program's */
                for (int offset = 0; offset < 64; offset += 16) /* where the vertices begin: how much is left behind the last one */
                    for (int indexed = 0; indexed < 2; indexed++) {
                        void *mem = own ? mmap(NULL, LENGTH, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0) : NULL;
                        id<MTLBuffer> b = own ? [d newBufferWithBytesNoCopy:mem length:LENGTH options:MTLResourceStorageModeShared deallocator:nil] : [d newBufferWithLength:LENGTH options:MTLResourceStorageModeShared];
                        const unsigned first = (LENGTH - offset) / 48 - 3;
                        for (unsigned i = 0; i < 3; i++) {
                            const struct vertex v = {{i == 1 ? 3 : -1, i == 2 ? 3 : -1, 0, 1}, {.2, .1}, {0, 0}, {.2, .3, .6, 1}};
                            memcpy((char *)b.contents + offset + (first + i) * 48, &v, sizeof(v));
                        }
                        const uint16_t index[] = {first, first + 1, first + 2};
                        MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:SIDE height:SIDE mipmapped:NO];
                        t.storageMode = MTLStorageModeShared, t.usage = MTLTextureUsageRenderTarget;
                        MTLRenderPassDescriptor *r = [MTLRenderPassDescriptor renderPassDescriptor];
                        r.colorAttachments[0].texture = [d newTextureWithDescriptor:t], r.colorAttachments[0].loadAction = MTLLoadActionClear, r.colorAttachments[0].storeAction = MTLStoreActionStore;
                        const unsigned long long before = host_failed();
                        id<MTLCommandBuffer> c = [q commandBuffer];
                        id<MTLRenderCommandEncoder> n = [c renderCommandEncoderWithDescriptor:r];
                        [n setRenderPipelineState:s], [n setVertexBuffer:b offset:offset atIndex:0];
                        if (indexed) [n drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:3 indexType:MTLIndexTypeUInt16 indexBuffer:[d newBufferWithBytes:index length:6 options:0] indexBufferOffset:0];
                        else [n drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:first vertexCount:3];
                        [n endEncoding], [c commit], [c waitUntilCompleted];
                        uint8_t px[SIDE * SIDE * 4];
                        [r.colorAttachments[0].texture getBytes:px bytesPerRow:SIDE * 4 fromRegion:MTLRegionMake2D(0, 0, SIDE, SIDE) mipmapLevel:0];
                        int wrong = 0;
                        for (int i = 0; i < SIDE * SIDE; i++) wrong += abs(px[4 * i] - 102) > 1 || abs(px[4 * i + 1] - 102) > 1 || abs(px[4 * i + 2] - 153) > 1;
                        const unsigned long long failed = host_failed() - before;
                        cases++;
                        if (failed || wrong || c.error) bad++, printf("%s, %s memory, from byte %d, %s: %llu failed jobs, %d wrong pixels%s WRONG\n", name.UTF8String, own ? "the program's" : "the plug-in's", offset, indexed ? "indices" : "no indices", failed, wrong, c.error ? ", an error" : "");
                    }
        }
        printf("buffer_end: %d of %d draws wrong: %s\n", bad, cases, bad ? "FAILED" : "PASSED");
        return bad != 0;
    }
}
