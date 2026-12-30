/* SPDX-License-Identifier: MIT */
/* Metal's functions that pack and unpack small numbers, and code that LLVM turns into functions for bits, on this Mac's GPU and on ours: pack PLUGIN.bundle */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <mach/mach.h>
mach_port_t host_service(void);
@interface NSObject (Plugin)
- (id)initWithAcceleratorPort:(mach_port_t)port;
@end
enum { N = 4096 };
static const struct { const char *name, *code; int halves; } functions[] = {
#define UNPACK(n, a, c) {"unpack_" n "_to_float", "float" c " v = unpack_" n "_to_float(" a "); o[i] = as_type<uint4>(float4(v" }, {"unpack_" n "_to_half", "half" c " v = unpack_" n "_to_half(" a "); o[i] = as_type<uint4>(float4(float" c "(v)", 1}
    UNPACK("unorm4x8", "u[i]", "4"), UNPACK("snorm4x8", "u[i]", "4"), UNPACK("unorm2x16", "u[i]", "2"), UNPACK("snorm2x16", "u[i]", "2"), UNPACK("unorm10a2", "u[i]", "4"), UNPACK("unorm565", "ushort(u[i])", "3"),
#define PACK(n, s) {"pack_float_to_" n, "o[i] = uint4(pack_float_to_" n "(f[i]" s "), uint3(0"}, {"pack_half_to_" n, "o[i] = uint4(pack_half_to_" n "(half4(f[i])" s "), uint3(0", 1}
    PACK("unorm4x8", ""), PACK("snorm4x8", ""), PACK("unorm2x16", ".xy"), PACK("snorm2x16", ".xy"), PACK("unorm10a2", ""), PACK("unorm565", ".xyz"),
#define BITS(n, x) {"bits: " n, "uint x = u[i]; " x " o[i] = uint4(x, uint3(0"}
    BITS("reversed by hand", "x = x << 16 | x >> 16; x = (x & 0x55555555u) << 1 | (x & 0xaaaaaaaau) >> 1; x = (x & 0x33333333u) << 2 | (x & 0xccccccccu) >> 2; x = (x & 0x0f0f0f0fu) << 4 | (x & 0xf0f0f0f0u) >> 4; x = (x & 0x00ff00ffu) << 8 | (x & 0xff00ff00u) >> 8;"),
    BITS("bytes swapped by hand", "x = x << 24 | (x & 0xff00u) << 8 | (x >> 8 & 0xff00u) | x >> 24;"),
    BITS("counted by hand", "uint n = 0, y = x & 0xffff; while (y) { y &= y - 1; n++; } x = n;"),
    BITS("reversed", "x = reverse_bits(x);"), BITS("zeros", "x = clz(x) << 16 | ctz(x) << 8 | popcount(x);")};
static int run(id<MTLDevice> d, int k, const uint32_t *u, const float *f, uint32_t *out) {
    NSError *e = nil;
    const char *c = functions[k].code, *rest = strstr(functions[k].name, "565_") ? ", 0));" : strstr(functions[k].name, "2x16_") ? ", 0, 0));" : "));";
    id<MTLLibrary> l = [d newLibraryWithSource:[NSString stringWithFormat:@"#include <metal_stdlib>\nusing namespace metal; kernel void k(device const uint *u [[buffer(0)]], device const float4 *f [[buffer(1)]], device uint4 *o [[buffer(2)]], uint i [[thread_position_in_grid]]) { %s%s }", c, rest] options:nil error:&e];
    if (!l) return printf("no function: %s\n", e.description.UTF8String), 0;
    id<MTLComputePipelineState> p = [d newComputePipelineStateWithFunction:[l newFunctionWithName:@"k"] error:&e];
    if (!p) return printf("no pipeline: %s\n", e.description.UTF8String), 0;
    id<MTLBuffer> o = [d newBufferWithLength:N * 16 options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> b = [[d newCommandQueue] commandBuffer];
    id<MTLComputeCommandEncoder> q = [b computeCommandEncoder];
    [q setComputePipelineState:p], [q setBuffer:[d newBufferWithBytes:u length:N * 4 options:MTLResourceStorageModeShared] offset:0 atIndex:0];
    [q setBuffer:[d newBufferWithBytes:f length:N * 16 options:MTLResourceStorageModeShared] offset:0 atIndex:1], [q setBuffer:o offset:0 atIndex:2];
    [q dispatchThreadgroups:MTLSizeMake(N / 64, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)], [q endEncoding], [b commit], [b waitUntilCompleted];
    if (b.status != MTLCommandBufferStatusCompleted) return printf("failed: %s\n", b.error.description.UTF8String), 0;
    return memcpy(out, o.contents, N * 16), 1;
}
int main(int argc, char **argv) {
    static uint32_t u[N], a[N * 4], o[N * 4];
    static float f[N * 4];
    int bad = 0;
    setvbuf(stdout, NULL, _IOLBF, 0), setenv("MALUM_G77_APP", "1", 0), srandom(1);
    static const uint32_t edges[] = {0, ~0u, 0x80008000, 0x7fff7fff, 0x80018001, 0x80808080, 0x7f7f7f7f, 0x0000ffff};
    for (int i = 0; i < N; i++) u[i] = i < 8 ? edges[i] : (uint32_t)random() << 1 ^ (uint32_t)random();
    for (int i = 0; i < N * 4; i++) f[i] = i < 40 ? (i / 4 - 5) * .5f : (random() % 20001 - 10000) / 8000.f;
    @autoreleasepool {
        NSBundle *b = [NSBundle bundleWithPath:@(argc > 1 ? argv[1] : "")];
        id<MTLDevice> ours = [b load] ? [[b.principalClass alloc] initWithAcceleratorPort:host_service()] : nil, apple = MTLCreateSystemDefaultDevice();
        if (!ours || !apple) return printf("no plug-in, or no GPU\n"), 2;
        for (unsigned k = 0; k < sizeof(functions) / sizeof(functions[0]); k++) {
            int w = 0, most = 0, unpacks = functions[k].name[0] == 'u';
            const int ok = run(apple, k, u, f, a) && run(ours, k, u, f, o);
            /* unpacked: the last digits may differ. Packed: each part by one, where the value lies between two numbers; from
             * halves to 16 bits by what a half cannot tell apart, as Apple multiplies in halves. */
            for (int i = 0; ok && i < N * 4; i++) {
                if (unpacks) w += fabsf(((float *)a)[i] - ((float *)o)[i]) > (functions[k].halves ? 1e-3f : 1e-6f);
                else if (functions[k].name[0] == 'b') w += a[i] != o[i];
                else if (a[i] != o[i]) {
                    static const int sizes[6][4] = {{8, 8, 8, 8}, {8, 8, 8, 8}, {16, 16}, {16, 16}, {10, 10, 10, 2}, {5, 6, 5}};
                    const int *s = sizes[(k - 12) / 2];
                    for (int n = 0, at = 0; n < 4 && s[n]; at += s[n++]) {
                        const int m = (1 << s[n]) - 1, x = abs((int)(a[i] >> at & m) - (int)(o[i] >> at & m)), d = x > m / 2 ? m + 1 - x : x;
                        w += d > (functions[k].halves && s[n] == 16 ? 32 : 1);
                        if (d > most) most = d;
                    }
                }
            }
            printf("%s: %d values differ, by at most %d, %s\n", functions[k].name, w, most, ok && !w ? "PASSED" : "FAILED"), bad += !ok || w;
        }
    }
    return bad != 0;
}
