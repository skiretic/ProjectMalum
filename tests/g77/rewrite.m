/* SPDX-License-Identifier: MIT */
/* rewrite: a small buffer gets new bytes between two draws that use it, over and over, as with OpenGL's glBufferSubData: by a
 * blit, and by a kernel; in one command buffer or one for each, waited for or not, so that the GPU is sometimes still busy
 * with the buffer and sometimes not; and in memory of Metal's or of the program's own. Each draw has to see its own bytes.
 * Last, what Metal allows as well: the processor writes a buffer after the draw is encoded, or after its encoder has ended, and
 * commits only then.
 * As WindowServer (PROG) nothing is drawn: there the plug-in takes no shaders from source, so that says nothing about it.
 *   rewrite PLUGIN.bundle|- [WORD]     "-": this Mac's GPU. WORD: only cases whose name has it.  PROG=name: as that program
 *
 * From malum-metal/programs/tests/rewrite.m of MordorMinion/ProjectMalum (branch rk3588, 15cee5f), Copyright (c) 2026 cam396 and
 * contributors, MIT; the plug-in as an argument, the choice of cases and late() are new. */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <mach/mach.h>
#ifdef DEVICE
#include <IOKit/IOKitLib.h>
static mach_port_t host_service(void) { return IOServiceGetMatchingService(0, IOServiceMatching("IOAccelerator")); }
#else
mach_port_t host_service(void);
#endif
@interface NSObject (Plugin)
- (id)initWithAcceleratorPort:(mach_port_t)port;
@end
static NSString *const src =
    @"#include <metal_stdlib>\nusing namespace metal;\nstruct V{float4 p[[position]];float4 c[[flat]];};\n"
     "struct In{packed_float2 p;packed_float2 pad;};\n"
     "static float4 color(uint t){ return float4(float(t%256)/255,float(t/256)/255,.5,1); }\n"
     /* vertices, or numbers of corners in the index buffer, or the tile's number are what changes */
     "struct Fetched{float2 p[[attribute(0)]];float2 n[[attribute(1)]];};\n"
     "vertex V fetched(Fetched v[[stage_in]]){ V o; o.p=float4(v.p,0,1); o.c=color(uint(v.n.x)); return o; "
     "}\n"
     "vertex V indexed(uint i[[vertex_id]]){ uint t=i/4; float2 q=float2(t%16+(i&1),t/16+(i>>1&1))/8-1; V o;"
     " o.p=float4(q.x,-q.y,0,1); o.c=color(t); return o; }\n"
     "vertex V counted(uint i[[vertex_id]],constant uint&t[[buffer(1)]]){ float2 "
     "q=float2(t%16+(i&1),t/16+(i>>1))/8-1;"
     " V o; o.p=float4(q.x,-q.y,0,1); o.c=color(t); return o; }\n"
     "fragment float4 f(V i[[stage_in]]){ return i.c; }\n"
     "kernel void move(device const uint*a[[buffer(0)]],device uint*b[[buffer(1)]],uint "
     "i[[thread_position_in_grid]]){"
     " b[i]=a[i]; }";
enum { SIDE = 16, TILES = SIDE * SIDE, PIXELS = SIDE * 4, BYTES = 128 };
static id<MTLBuffer> buffer(id<MTLDevice> d, int own) {
    const size_t n = TILES * BYTES + 16384 & ~16383;
    if (!own) return [d newBufferWithLength:n options:MTLResourceStorageModePrivate];
    void *memory = NULL;
    return posix_memalign(&memory, 16384, n) ? nil
                                             : [d newBufferWithBytesNoCopy:memory
                                                                    length:n
                                                                   options:0
                                                               deallocator:^(void *p, NSUInteger length) {
                                                                 free(p);
                                                               }];
}
static void corners(uint8_t *to, int k, uint32_t t) { /* what tile t's draw reads */
    for (int c = 0; c < 4 && k == 0; c++)
        memcpy(to + 16 * c, (float[4]){(float)(t % SIDE + (c & 1)) / (SIDE / 2) - 1, 1 - (float)(t / SIDE + (c >> 1)) / (SIDE / 2), (float)t, 0}, 16);
    if (k == 1) memcpy(to, (uint32_t[6]){t * 4, t * 4 + 1, t * 4 + 2, t * 4 + 2, t * 4 + 1, t * 4 + 3}, 24);
    if (k == 2) memcpy(to, &t, 4);
}
/* when: 0 before the draw is encoded, 1 after it, 2 after endEncoding, 3 after one more encoder that reads the target. A command buffer for each tile. */
static int late(id<MTLDevice> d, id<MTLCommandQueue> q, id<MTLTexture> target, id<MTLRenderPipelineState> *draw, NSString **names, const char *only) {
    static const char *const at[] = {"before the draw", "after the draw", "after endEncoding", "after another encoder"};
    int bad = 0;
    id<MTLBuffer> aside = [d newBufferWithLength:4096 options:0];
    for (int own = 0; own < 2; own++) for (int k = 0; k < 3; k++) for (int when = 0; when < 4; when++) @autoreleasepool {
        char name[120];
        snprintf(name, sizeof name, "%s by the processor, %s%s", names[k].UTF8String, at[when], own ? ", own memory" : "");
        if (only && !strstr(name, only)) continue;
        const size_t n = TILES * BYTES + 16384 & ~16383;
        void *memory = NULL;
        if (own) posix_memalign(&memory, 16384, n);
        id<MTLBuffer> b = own ? [d newBufferWithBytesNoCopy:memory length:n options:0 deallocator:nil] : [d newBufferWithLength:n options:0];
        memset(b.contents, 0, n);
        id<MTLCommandBuffer> cb = nil;
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor new];
        pass.colorAttachments[0].texture = target, pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        for (uint32_t t = 0; t < TILES; t++) {
            cb = [q commandBuffer];
            pass.colorAttachments[0].loadAction = t ? MTLLoadActionLoad : MTLLoadActionClear;
            uint8_t *to = (uint8_t *)b.contents + t * BYTES;
            if (when == 0) corners(to, k, t);
            id<MTLRenderCommandEncoder> r = [cb renderCommandEncoderWithDescriptor:pass];
            [r setRenderPipelineState:draw[k]];
            if (k != 1) [r setVertexBuffer:b offset:t * BYTES atIndex:k ? 1 : 2];
            if (k == 1) [r drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6 indexType:MTLIndexTypeUInt32 indexBuffer:b indexBufferOffset:t * BYTES];
            else [r drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
            if (when == 1) corners(to, k, t);
            [r endEncoding];
            if (when == 3) {
                id<MTLBlitCommandEncoder> c = [cb blitCommandEncoder];
                [c copyFromTexture:target sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(4, 4, 1) toBuffer:aside
                    destinationOffset:0 destinationBytesPerRow:256 destinationBytesPerImage:1024];
                [c endEncoding];
            }
            if (when >= 2) corners(to, k, t);
            [cb commit];
        }
        [cb waitUntilCompleted];
        static uint8_t out[PIXELS][PIXELS][4];
        [target getBytes:out bytesPerRow:PIXELS * 4 fromRegion:MTLRegionMake2D(0, 0, PIXELS, PIXELS) mipmapLevel:0];
        unsigned wrong = 0;
        for (unsigned t = 0; t < TILES; t++) {
            const uint8_t *p = out[t / SIDE * 4 + 2][t % SIDE * 4 + 2];
            wrong += p[0] != t % 256 || p[1] != t / 256 || p[3] != 255;
        }
        printf("%s %s: %u of %d tiles wrong\n", wrong ? "FAIL" : "ok  ", name, wrong, TILES), bad += wrong != 0;
    }
    return bad;
}
int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0), setenv("MALUM_G77_APP", "1", 0);
    if (getenv("PROG")) setprogname(getenv("PROG"));
    const char *only = argc > 2 ? argv[2] : NULL;
    @autoreleasepool {
        NSError *e = nil;
        int bad = 0;
        NSBundle *plugin = argc > 1 && strcmp(argv[1], "-") ? [NSBundle bundleWithPath:@(argv[1])] : nil;
        if (!plugin && argc > 1 && strcmp(argv[1], "-")) return printf("no plug-in %s\n", argv[1]), 2;
        id<MTLDevice> d = plugin ? ([plugin load] ? [[plugin.principalClass alloc] initWithAcceleratorPort:host_service()] : nil) : MTLCreateSystemDefaultDevice();
        if (!d) return printf("no device\n"), 2;
        printf("%s\n", d.name.UTF8String);
        id<MTLLibrary> lib = [d newLibraryWithSource:src options:nil error:&e];
        id<MTLCommandQueue> q = [d newCommandQueue];
        NSString *names[3] = {@"fetched", @"indexed", @"counted"};
        id<MTLRenderPipelineState> draw[3] = {nil};
        for (int k = 0; k < 3 && lib; k++) {
            MTLRenderPipelineDescriptor *rd = [MTLRenderPipelineDescriptor new];
            rd.vertexFunction = [lib newFunctionWithName:names[k]];
            rd.fragmentFunction = [lib newFunctionWithName:@"f"];
            rd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
            if (k == 0) {
                rd.vertexDescriptor = [MTLVertexDescriptor vertexDescriptor];
                for (int a = 0; a < 2; a++) {
                    rd.vertexDescriptor.attributes[a].format = MTLVertexFormatFloat2;
                    rd.vertexDescriptor.attributes[a].offset = 8 * a;
                    rd.vertexDescriptor.attributes[a].bufferIndex = 2;
                }
                rd.vertexDescriptor.layouts[2].stride = 16;
            }
            draw[k] = [d newRenderPipelineStateWithDescriptor:rd error:&e];
        }
        id<MTLComputePipelineState> move =
            lib ? [d newComputePipelineStateWithFunction:[lib newFunctionWithName:@"move"] error:&e] : nil;
        if (!move || !draw[0] || !draw[1] || !draw[2])
            return printf("FAIL %s\n", e.localizedDescription.UTF8String), 1;
        MTLTextureDescriptor *td =
            [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                               width:PIXELS
                                                              height:PIXELS
                                                           mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget;
        id<MTLTexture> target = [d newTextureWithDescriptor:td];
        for (int own = 0; own < 2; own++)
            for (int commits = 0; commits < 4;
                 commits++)                       /* one; one per draw; each waited for; every third */
                for (int way = 0; way < 3; way++) /* blit, kernel, a blit that the kernel reads */
                    for (int k = 0; k < 3; k++)   /* what the buffer is */
                        for (int step = 0; step < (k == 2 ? 2 : 3);
                             step++) @autoreleasepool { /* the same place, another, packed */
                            char name[160];
                            snprintf(name, sizeof name, "%s by a %s, %s place, commits %d%s", names[k].UTF8String,
                                     way == 2 ? "blit and a kernel" : way ? "kernel" : "blit",
                                     step == 2 ? "a packed" : step ? "another" : "the same", commits, own ? ", own memory" : "");
                            if (only && !strstr(name, only)) continue;
                            id<MTLBuffer> all = [d newBufferWithLength:TILES * BYTES options:0],
                                          between = buffer(d, own), one = buffer(d, own);
                            for (uint32_t t = 0; t < TILES; t++) {
                                uint8_t *to = (uint8_t *)all.contents + t * BYTES;
                                if (k == 0) {
                                    for (int c = 0; c < 4; c++) {
                                        const float x = (float)(t % SIDE + (c & 1)) / (SIDE / 2) - 1,
                                                    y = 1 - (float)(t / SIDE + (c >> 1)) / (SIDE / 2);
                                        memcpy(to + 16 * c, (float[4]){x, y, (float)t, 0}, 16);
                                    }
                                } else if (k == 1) {
                                    const uint32_t corners[6] = {t * 4,     t * 4 + 1, t * 4 + 2,
                                                                 t * 4 + 2, t * 4 + 1, t * 4 + 3};
                                    memcpy(to, corners, sizeof corners);
                                } else {
                                    memcpy(to, &t, 4);
                                }
                            }
                            id<MTLCommandBuffer> cb = [q commandBuffer];
                            MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor new];
                            pass.colorAttachments[0].texture = target;
                            pass.colorAttachments[0].storeAction = MTLStoreActionStore;
                            for (uint32_t t = 0; t < TILES; t++) {
                                const NSUInteger bytes = step < 2 ? BYTES
                                                         : k      ? 24
                                                                  : 64,
                                                 at = step ? t * bytes + (step == 2) * 4 : 0;
                                if (way != 1) {
                                    id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
                                    [b copyFromBuffer:all
                                             sourceOffset:t * BYTES
                                                 toBuffer:way ? between : one
                                        destinationOffset:way ? 0 : at
                                                     size:bytes];
                                    [b endEncoding];
                                }
                                if (way) {
                                    id<MTLComputeCommandEncoder> x = [cb computeCommandEncoder];
                                    [x setComputePipelineState:move];
                                    [x setBuffer:way == 1 ? all : between
                                          offset:way == 1 ? t * BYTES : 0
                                         atIndex:0];
                                    [x setBuffer:one offset:at atIndex:1];
                                    [x dispatchThreadgroups:MTLSizeMake(1, 1, 1)
                                        threadsPerThreadgroup:MTLSizeMake(bytes / 4, 1, 1)];
                                    [x endEncoding];
                                }
                                pass.colorAttachments[0].loadAction =
                                    t ? MTLLoadActionLoad : MTLLoadActionClear;
                                id<MTLRenderCommandEncoder> r = [cb renderCommandEncoderWithDescriptor:pass];
                                [r setRenderPipelineState:draw[k]];
                                if (k == 0) [r setVertexBuffer:one offset:at atIndex:2];
                                if (k == 2) [r setVertexBuffer:one offset:at atIndex:1];
                                if (k == 1)
                                    [r drawIndexedPrimitives:MTLPrimitiveTypeTriangle
                                                  indexCount:6
                                                   indexType:MTLIndexTypeUInt32
                                                 indexBuffer:one
                                           indexBufferOffset:at];
                                else
                                    [r drawPrimitives:MTLPrimitiveTypeTriangleStrip
                                          vertexStart:0
                                          vertexCount:4];
                                [r endEncoding];
                                if (commits && t + 1 < TILES) {
                                    [cb commit];
                                    if (commits == 2 || (commits == 3 && t % 3 == 0)) [cb waitUntilCompleted];
                                    cb = [q commandBuffer];
                                }
                            }
                            [cb commit];
                            [cb waitUntilCompleted];
                            static uint8_t out[PIXELS][PIXELS][4];
                            [target getBytes:out
                                 bytesPerRow:PIXELS * 4
                                  fromRegion:MTLRegionMake2D(0, 0, PIXELS, PIXELS)
                                 mipmapLevel:0];
                            unsigned wrong = 0;
                            for (unsigned t = 0; t < TILES; t++) {
                                const uint8_t *p = out[t / SIDE * 4 + 2][t % SIDE * 4 + 2],
                                              *u = out[t / SIDE * 4 + 1][t % SIDE * 4];
                                wrong += p[0] != t % 256 || p[1] != t / 256 || memcmp(p, u, 4);
                            }
                            if (wrong || cb.error)
                                printf("FAIL %s: %u of %d tiles\n", name, wrong, TILES), bad++;
                        }
        bad += late(d, q, target, draw, names, only);
        puts(bad ? "BAD" : "all good");
        return bad != 0;
    }
}
