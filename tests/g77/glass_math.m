/* SPDX-License-Identifier: MIT */
/* The calculations of glass in half precision, one at a time, on this Mac's GPU and on ours: glass_math PLUGIN.bundle */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <mach/mach.h>
mach_port_t host_service(void);
@interface NSObject (Plugin)
- (id)initWithAcceleratorPort:(mach_port_t)port;
@end
enum { N = 4096 };
/* x: a distance, -40 to 40 with 0 and -0; u: the pane's numbers */
static NSString *const head = @"#include <metal_stdlib>\nusing namespace metal;\n"
"struct U { half d[4]; half s[3]; half op0; float radius; float h, amount; float2x2 m; half zero; half pad; };\n"
"static float3 range(half x, half4 d) { float3 a = float3(d.xyz), b = float3(d.yzw); return saturate(fma(float3(x), 1.0 / (b - a), -a / (b - a))); }\n"
"static float3 range(half x, constant U &u) { return range(x, half4(u.d[0], u.d[1], u.d[2], u.d[3])); }\n"
"static half shift(half x, constant U &u) { half h = u.h, a = u.amount, t = saturate(-x * h); t = saturate(sqrt((2.0h - t) * t)); return a - t * a; }\n"
"static half lod(half x, constant U &u) { half3 r = half3(range(x, u)) * half3(u.s[0], u.s[1], u.s[2]); half o = u.op0 - (r.x + r.y + r.z); half b = u.radius * float(o); b = b < 2.0h ? half(float(b) * 0.5 + 1.0) : b; return max(0.0h, log2(b)); }\n"
"kernel void k(device const half *in [[buffer(0)]], constant U &u [[buffer(1)]], device float4 *o [[buffer(2)]], uint i [[thread_position_in_grid]]) { half x = in[i]; o[i] = %s; }\n";
/* KNOWN is 0, but only the last stage of the compiler knows it, like the values from WindowServer's buffers. It has to
 * give what Metal gives for zeros that it reads (ours: the code for our GPU, where it's not the same). */
#define KNOWN "half4(log2(1.0h), log(1.0h), log10(1.0h), sqrt(0.0h))"
static const struct { const char *name, *code; float most; const char *ours; } parts[] = {
    {"range, all distances 0", "float4(range(x, u), 0)", 0},
    {"range, all distances 0 and known to the compiler", "float4(range(x, u), 0)", 0, "float4(range(x, " KNOWN "), 0)"},
    {"range of the shifted distance", "float4(range(shift(x, u) + x, u), 0)", 0},
    {"shift", "float4(shift(x, u))", .06},
    {"mip level", "float4(lod(x, u))", .002},
    {"mip level of the shifted distance", "float4(lod(shift(x, u) + x, u))", .002},
    {"cover, the width is 0", "float4(saturate(float(-x / max(u.zero, 1e-4h)) + 0.5))", 0},
    {"log2", "float4(log2(abs(x) + 1.0h))", .004},
    {"mix", "float4(mix(0.3h, 0.9h, saturate(x * 0.025h)))", .001},
    {"curve", "[&] { half t = saturate(x * 0.25h + 0.5h) * 4.0h - 2.0h, q = t * t; return float4(fma(fma(fma(fma(2.95448e-03h, q, -3.44543e-02h), q, 0.168213h), q, -0.560546h), t, 0.5h)); }()", .002},
};
static int run(id<MTLDevice> d, const char *code, const uint16_t *x, const void *u, NSUInteger n, float *out) {
    NSError *e = nil;
    id<MTLLibrary> l = [d newLibraryWithSource:[NSString stringWithFormat:head, code] options:nil error:&e];
    if (!l) return printf("no function: %s\n", e.description.UTF8String), 0;
    id<MTLComputePipelineState> p = [d newComputePipelineStateWithFunction:[l newFunctionWithName:@"k"] error:&e];
    if (!p) return printf("no pipeline: %s\n", e.description.UTF8String), 0;
    id<MTLBuffer> o = [d newBufferWithLength:N * 16 options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> b = [[d newCommandQueue] commandBuffer];
    id<MTLComputeCommandEncoder> q = [b computeCommandEncoder];
    [q setComputePipelineState:p], [q setBuffer:[d newBufferWithBytes:x length:N * 2 options:MTLResourceStorageModeShared] offset:0 atIndex:0], [q setBytes:u length:n atIndex:1], [q setBuffer:o offset:0 atIndex:2];
    [q dispatchThreadgroups:MTLSizeMake(N / 64, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)], [q endEncoding], [b commit], [b waitUntilCompleted];
    return b.status == MTLCommandBufferStatusCompleted ? memcpy(out, o.contents, N * 16), 1 : (printf("failed: %s\n", b.error.description.UTF8String), 0);
}
int main(int argc, char **argv) {
    static __fp16 x[N];
    static float a[N * 4], o[N * 4];
    struct { __fp16 d[4], s[3], op0; float radius, h, amount, pad, m[4]; __fp16 zero, pad2; } u = {{0, 0, 0, 0}, {0, -.2, 0}, .8, 1.25 * 4, 1 / 20.f, -60, 0, {1, 0, 0, 1}, 0, 0};
    int bad = 0;
    setvbuf(stdout, NULL, _IOLBF, 0), setenv("MALUM_G77_APP", "1", 0);
    for (int i = 0; i < N; i++) x[i] = i ? (i - N / 2) * 40.f / (N / 2) : -0.f;
    @autoreleasepool {
        NSBundle *b = [NSBundle bundleWithPath:@(argc > 1 ? argv[1] : "")];
        id<MTLDevice> ours = [b load] ? [[b.principalClass alloc] initWithAcceleratorPort:host_service()] : nil, apple = MTLCreateSystemDefaultDevice();
        if (!ours || !apple) return printf("no plug-in, or no GPU\n"), 2;
        for (unsigned k = 0; k < sizeof(parts) / sizeof(parts[0]); k++) {
            const int ok = run(apple, parts[k].code, (uint16_t *)x, &u, sizeof(u), a) && run(ours, parts[k].ours ? parts[k].ours : parts[k].code, (uint16_t *)x, &u, sizeof(u), o);
            int w = 0, first = -1;
            float most = 0;
            for (int i = 0; ok && i < N * 4; i++) {
                const float e = isnan(a[i]) && isnan(o[i]) ? 0 : fabsf(a[i] - o[i]);
                if (!(e <= parts[k].most)) w++, first = first < 0 ? i : first;
                if (!(e <= most)) most = e;
            }
            printf("%s: %d values differ, at most %g, %s", parts[k].name, w, most, ok && !w ? "PASSED\n" : "FAILED"), bad += !ok || w;
            if (first >= 0) printf(", first x = %g: Metal %g, ours %g\n", (float)x[first / 4], a[first], o[first]);
            if (getenv("SHOW")) for (int i = 0; i < N; i += 256) printf("   x %g: Metal %g %g %g, ours %g %g %g\n", (float)x[i], a[i * 4], a[i * 4 + 1], a[i * 4 + 2], o[i * 4], o[i * 4 + 1], o[i * 4 + 2]);
        }
    }
    return bad != 0;
}
