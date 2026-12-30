/* SPDX-License-Identifier: MIT */
/* heap_place: does a picture depend on where the tiler's heap lies? The hardware takes the heap in chunks that end at multiples
 * of 2 MiB. With a heap that began shortly before one, triangles had wrong corners or were missing, as long as the program ran
 * (Maps, 2026-12-29). Each round is a process of its own: a small picture first, then a buffer that moves what comes after it, then
 * pictures that begin with a large mesh, which needs a large heap. 32 smaller ones cover the lower half, each in its own color. Every pixel
 * is compared.
 *   heap_place [KiB ...]     on the device; how much larger than 20 MiB the buffer is (default: 0 to 2 MiB) */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <spawn.h>
#include <sys/wait.h>
extern char **environ;
enum { SIDE = 512, SQUARES = 8, GRID = 48, LARGE = 240 };
static NSString *const src = @"#include <metal_stdlib>\nusing namespace metal; struct V{float4 p[[position]]; float4 c; float4 d;};\n"
    "vertex V vs(uint i[[vertex_id]], constant packed_float2 *at[[buffer(0)]], constant float4 &q[[buffer(1)]], constant float4 &c[[buffer(2)]]){\n"
    " V o; o.p=float4(q.xy+float2(at[i])*q.z,0,1); o.c=c; o.d=float4(float2(at[i]),0,0); return o;}\n"
    "fragment float4 fs(V v[[stage_in]]){return v.c+v.d*0.;}";
/* where the heaps of this process begin: their descriptors are in memory that the plug-in has mapped */
static uint32_t heaps(uint32_t *least, uint32_t *at, uint32_t *bytes) {
    uint32_t n = 0; mach_vm_address_t a = 0; *least = ~0u, *at = *bytes = 0;
    for (;;) {
        mach_vm_size_t s = 0; natural_t deep = 99; struct vm_region_submap_info_64 i; mach_msg_type_number_t c = VM_REGION_SUBMAP_INFO_COUNT_64;
        if (mach_vm_region_recurse(mach_task_self(), &a, &s, &deep, (vm_region_recurse_info_t)&i, &c)) break;
        if (i.user_tag == VM_MEMORY_IOKIT && i.protection & VM_PROT_READ) {
            uint32_t w[8]; mach_vm_size_t got = 0;
            if (!mach_vm_read_overwrite(mach_task_self(), a, sizeof(w), (mach_vm_address_t)w, &got) && w[0] == 0x329 && w[1] >= 1u << 21) {
                const uint32_t first = (0x200000 - w[2] % 0x200000) >> 10; n++; if (w[1] > *bytes) *least = first, *at = w[2], *bytes = w[1];
            }
        }
        a += s;
    }
    return n;
}
static void mesh(id<MTLDevice> d, int n, id<MTLBuffer> __strong *vb, id<MTLBuffer> __strong *ib) {
    *vb = [d newBufferWithLength:(NSUInteger)((n + 1) * (n + 1) * 8) options:0], *ib = [d newBufferWithLength:(NSUInteger)(n * n * 12) options:0];
    float *v = (*vb).contents; uint16_t *x = (*ib).contents;
    for (int j = 0; j <= n; j++) for (int i = 0; i <= n; i++) *v++ = (float)i / n, *v++ = (float)j / n;
    for (int j = 0; j < n; j++) for (int i = 0; i < n; i++) { const int o = j * (n + 1) + i, k[6] = {0, 1, n + 1, 1, n + 2, n + 1}; for (int c = 0; c < 6; c++) *x++ = (uint16_t)(o + k[c]); }
}
static int round_of(uint32_t kib) { @autoreleasepool {
    alarm(30); NSError *err = nil; id<MTLDevice> d = MTLCreateSystemDefaultDevice(); if (!d) return 2;
    id<MTLBuffer> front = nil;
    id<MTLLibrary> l = [d newLibraryWithSource:src options:nil error:&err]; if (!l) { printf("no library: %s\n", err.localizedDescription.UTF8String); return 2; }
    MTLRenderPipelineDescriptor *p = [MTLRenderPipelineDescriptor new]; p.vertexFunction = [l newFunctionWithName:@"vs"]; p.fragmentFunction = [l newFunctionWithName:@"fs"];
    p.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; id<MTLRenderPipelineState> ps = [d newRenderPipelineStateWithDescriptor:p error:&err]; if (!ps) return 2;
    id<MTLBuffer> vb, ib, lv, li; mesh(d, GRID, &vb, &ib); mesh(d, LARGE, &lv, &li);
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:SIDE height:SIDE mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget; td.storageMode = MTLStorageModeShared; id<MTLTexture> t = [d newTextureWithDescriptor:td]; id<MTLCommandQueue> q = [d newCommandQueue];
    static uint32_t got[SIDE * SIDE]; uint32_t wrong = 0, frames = 0, failed = 0;
    for (int f = -1; f < 6; f++) @autoreleasepool {
        if (!f) front = [d newBufferWithLength:(20u << 20) + ((NSUInteger)kib << 10) options:MTLResourceStorageModePrivate];
        id<MTLCommandBuffer> cb = [q commandBuffer]; MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = t; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp]; [e setRenderPipelineState:ps];
        for (int n = f < 0 ? 0 : -1; n < (f < 0 ? 4 : SQUARES * SQUARES / 2); n++) {
            const float z = 2.f / SQUARES, at[4] = {n < 0 ? -1 : -1 + z * (n % SQUARES), n < 0 ? -1 : -1 + z * (n / SQUARES), n < 0 ? 2 : z, 0}, c[4] = {(n < 0 ? 255 : n * 4 + 3) / 255.f, (255 - (n < 0 ? 0 : n * 3)) / 255.f, (f + 1) / 255.f, 1};
            const int g = n < 0 ? LARGE : GRID; [e setVertexBuffer:n < 0 ? lv : vb offset:0 atIndex:0]; [e setVertexBytes:at length:16 atIndex:1]; [e setVertexBytes:c length:16 atIndex:2];
            [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)(g * g * 6) indexType:MTLIndexTypeUInt16 indexBuffer:n < 0 ? li : ib indexBufferOffset:0];
        }
        [e endEncoding]; [cb commit]; [cb waitUntilCompleted]; failed += cb.status != MTLCommandBufferStatusCompleted;
        if (f < 0) continue;
        [t getBytes:got bytesPerRow:SIDE * 4 fromRegion:MTLRegionMake2D(0, 0, SIDE, SIDE) mipmapLevel:0]; uint32_t w = 0;
        for (int y = 0; y < SIDE; y++) for (int i = 0; i < SIDE; i++) {
            const uint32_t n = (uint32_t)((SIDE - 1 - y) / (SIDE / SQUARES) * SQUARES + i / (SIDE / SQUARES)), large = n >= SQUARES * SQUARES / 2, want = (large ? 255 : n * 4 + 3) | (large ? 255 : 255 - n * 3) << 8 | (uint32_t)(f + 1) << 16 | 255u << 24;
            w += got[y * SIDE + i] != want;
        }
        wrong += w; frames += w != 0;
    }
    uint32_t least, at, bytes; const uint32_t n = heaps(&least, &at, &bytes);
    printf("%s %5u KiB more in front, largest heap %u MiB at %08x, first chunk %4u KiB: %u of 6 pictures wrong, %u pixels, %u failed\n", frames || failed ? "FAIL" : "ok  ", kib, bytes >> 20, at, n ? least : 0, frames, wrong, failed);
    (void)front; return frames || failed; } }
int main(int c, char **v) {
    setvbuf(stdout, NULL, _IOLBF, 0); if (c == 3 && !strcmp(v[1], "one")) return round_of((uint32_t)atoi(v[2]));
    int bad = 0, rounds = 0;
    for (int i = 1; c > 1 ? i < c : i <= 64; i++) {
        char k[16]; snprintf(k, sizeof(k), "%d", c > 1 ? atoi(v[i]) : (i - 1) * 32); char *a[] = {v[0], "one", k, NULL}; pid_t p; int s = 0;
        if (posix_spawn(&p, v[0], NULL, NULL, a, environ)) return 2; waitpid(p, &s, 0); bad += s != 0; rounds++;
    }
    printf("heap_place: %s, %d of %d places bad\n", bad ? "FAILED" : "PASSED", bad, rounds); return bad != 0; }
