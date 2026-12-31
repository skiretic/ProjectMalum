// SPDX-License-Identifier: MIT
/* Apple's OpenCL on our Metal device: small kernels whose results are known.
 *   opencl PLUGIN.bundle [none]   on a Mac: with the plug-in on the simulated GPU in place of this Mac's. MAC=1: this Mac's own GPU
 *   opencl-device [none]          with the GPU that OpenCL finds
 * ONLY=n: one kernel. none: right is that OpenCL offers no GPU.
 * Exit: 0 right, 1 wrong numbers or an error, 3 no device that uses the GPU (with "none": there is one). */
#define CL_SILENCE_DEPRECATION 1
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <OpenCL/opencl.h>
#include <objc/runtime.h>
#ifndef DEVICE
unsigned host_service(void);
unsigned long host_jobs(void);
extern id<MTLDevice> our_device;
@interface NSObject (Device)
- (id)initWithAcceleratorPort:(mach_port_t)port;
@end
static uint64_t mac_id;
static uint64_t as_this_mac(id self, SEL _cmd) { return mac_id; } /* OpenCL looks for the device of the display's accelerator */
#endif
enum { N = 4096, SIDE = 64 };
static const char *source =
    "kernel void constant_only(global const uint *a, global uint *b, uint m) { b[get_global_id(0)] = 7; }\n"
    "kernel void ids(global const uint *a, global uint *b, uint m) { b[get_global_id(0)] = (uint)get_global_id(0) * 3; }\n"
    "kernel void copies(global const uint *a, global uint *b, uint m) { size_t i = get_global_id(0); b[i] = a[i]; }\n"
    "kernel void mixes(global const uint *a, global uint *b, uint m) { size_t i = get_global_id(0); uint x = a[i]; for (uint j = 0; j < 16; j++) x = x * m + (uint)i; b[i] = x; }\n"
    "kernel void places(global const uint *a, global uint *b, uint m) { size_t i = get_global_id(0) - get_global_offset(0), j = get_global_id(1) - get_global_offset(1);"
    " b[j * get_global_size(0) + i] = (uint)(get_global_id(0) | get_global_id(1) << 8 | get_work_dim() << 16 | get_local_id(0) << 20 | get_group_id(1) << 24); }\n"
    "kernel void sums(global const uint *a, global uint *b, uint m, local uint *l) { size_t i = get_local_id(0); l[i] = a[get_global_id(0)]; barrier(CLK_LOCAL_MEM_FENCE);"
    " uint s = 0; for (size_t k = 0; k <= i; k++) s += l[k]; b[get_global_id(0)] = s; }\n"
    "kernel void counts(global const uint *a, global uint *b, uint m) { atomic_add((volatile global uint *)&b[a[get_global_id(0)] % 16], 1u); }\n"
    "kernel void floats(global const uint *a, global uint *b, uint m) { size_t i = get_global_id(0); float4 v = (float4)(i, i + 1, i + 2, i + 3); b[i] = (uint)(dot(v, (float4)(1, 2, 3, 4)) + sqrt((float)(i * i))); }\n"
    "kernel void pictures(global const uint *a, global uint *b, uint m, read_only image2d_t from, write_only image2d_t to) { const sampler_t s = CLK_NORMALIZED_COORDS_FALSE | CLK_ADDRESS_CLAMP_TO_EDGE | CLK_FILTER_NEAREST;"
    " int2 at = (int2)(get_global_id(0), get_global_id(1)); uint4 v = read_imageui(from, s, at); b[at.y * 64 + at.x] = v.x | v.y << 8 | v.z << 16 | v.w << 24; write_imageui(to, at, v.wzyx); }\n"
    "kernel void longs(global const uint *a, global uint *b, uint m) { size_t i = get_global_id(0); ulong x = (ulong)a[i] * m + i; long y = (long)a[i] - 0x80000000L; b[i] = (uint)(x >> 32) ^ (uint)x ^ (uint)(y >> 3) ^ (uint)(x / 1000); }\n"
    "kernel void converts(global const uint *a, global uint *b, uint m) { size_t i = get_global_id(0); float f = (float)((int)i - 2048) / 8 + .3f;"
    " b[i] = convert_uchar_sat(f) | (uint)(uchar)convert_char_sat_rte(f) << 8 | (uint)as_ushort(convert_short_rtn(f)) << 16; }\n"
    "kernel void loads(global const uint *a, global uint *b, uint m) { size_t i = get_global_id(0); uint4 v = vload4(i / 4, a); uint3 t = vload3(i / 4, a); vstore2((uint2)(v.w + t.z, v.x ^ t.y), i / 2, b); }\n"
    "kernel void copied(global const uint *a, global uint *b, uint m, local uint *l) { event_t e = async_work_group_copy(l, a + get_group_id(0) * 32, 32, 0); wait_group_events(1, &e);"
    " b[get_global_id(0)] = l[31 - get_local_id(0)] + (uint)get_num_groups(0) + (uint)get_local_size(0) + (uint)get_global_size(0); }\n"
    "kernel void functions(global const uint *a, global uint *b, uint m) { float x = (float)(get_global_id(0) + 1) / 512; float c, s = sincos(x, &c);"
    " b[get_global_id(0)] = (uint)(1000 * (s * s + c * c) + .5f) + (uint)(1000 * exp(log(x)) / x + .5f) + (uint)(1000 * hypot(3 * x, 4 * x) / x + .5f) + (uint)(1000 * pow(x, 2.f) / (x * x) + .5f) + mul_hi(65536u, 131072u) + add_sat(~0u, 5u) + (uint)(512 * fmod(x, 3.f) + .5f); }\n";
static const char *const kinds[] = {"constant_only", "ids", "copies", "mixes", "places", "sums", "counts", "floats", "pictures", "longs", "converts", "loads", "copied", "functions"};
enum { KINDS = sizeof(kinds) / sizeof(*kinds), PLACES = 4, SUMS = 5, COUNTS = 6, PICTURES = 8, COPIED = 12, M = 1664525 };
static uint32_t a[N], b[N], want[N], picture[N];
static uint32_t wanted(int n, uint32_t i) {
    uint32_t x = a[i];
    switch (n) {
    case 0: return 7;
    case 1: return i * 3;
    case 2: return a[i];
    case 3: for (int j = 0; j < 16; j++) x = x * M + i; return x;
    case PLACES: return (i % 64 + 3) | (i / 64 + 5) << 8 | 2 << 16 | i % 8 << 20 | i / 64 / 4 << 24;
    case SUMS: for (uint32_t k = i & ~31u; k < i; k++) x += a[k]; return x;
    case COUNTS: x = 0; for (uint32_t k = 0; k < N && i < 16; k++) x += a[k] % 16 == i; return x;
    case 9: {
        const uint64_t y = (uint64_t)x * M + i;
        const int64_t z = (int64_t)x - 0x80000000ll;
        return (uint32_t)(y >> 32) ^ (uint32_t)y ^ (uint32_t)(z >> 3) ^ (uint32_t)(y / 1000);
    }
    case 10: {
        const float f = (float)((int)i - 2048) / 8 + .3f;
        return (uint32_t)MIN(MAX(f, 0), 255) | (uint32_t)(uint8_t)(int)MIN(MAX(rintf(f), -128), 127) << 8 | (uint32_t)(uint16_t)(int)floorf(f) << 16;
    }
    case 11: return i & 1 ? a[i / 4 * 4] ^ a[i / 4 * 3 + 1] : a[i / 4 * 4 + 3] + a[i / 4 * 3 + 2];
    case COPIED: return a[(i | 31) - i % 32] + N / 32 + 32 + N;
    case 13: return 1000 + 1000 + 5000 + 1000 + 2 + ~0u + (i + 1) % 1536;
    case 7: return i + 2 * (i + 1) + 3 * (i + 2) + 4 * (i + 3) + i;
    }
    return a[i];
}
static bool run(cl_context c, cl_command_queue q, cl_program p, int n) {
    cl_int e = 0, r = 0;
    const cl_image_format format = {CL_RGBA, CL_UNSIGNED_INT8};
    const cl_image_desc desc = {.image_type = CL_MEM_OBJECT_IMAGE2D, .image_width = SIDE, .image_height = SIDE};
    const cl_uint m = M;
    memset(b, 0, sizeof(b));
    cl_kernel k = clCreateKernel(p, kinds[n], &e);
    if (e) return printf("%d %s: no kernel, %d  WRONG\n", n, kinds[n], e), false;
    cl_mem from = clCreateBuffer(c, CL_MEM_READ_ONLY | CL_MEM_COPY_HOST_PTR, sizeof(a), a, &e), to = clCreateBuffer(c, CL_MEM_READ_WRITE | CL_MEM_COPY_HOST_PTR, sizeof(b), b, &r);
    cl_mem pictures[2] = {0};
    e = e ?: r, e = e ?: clSetKernelArg(k, 0, sizeof(from), &from), e = e ?: clSetKernelArg(k, 1, sizeof(to), &to), e = e ?: clSetKernelArg(k, 2, sizeof(m), &m);
    if (n == SUMS || n == COPIED) e = e ?: clSetKernelArg(k, 3, 32 * 4, NULL);
    for (int i = 0; n == PICTURES && i < 2; i++)
        pictures[i] = clCreateImage(c, i ? CL_MEM_WRITE_ONLY : CL_MEM_READ_ONLY | CL_MEM_COPY_HOST_PTR, &format, &desc, i ? NULL : a, &r), e = e ?: r, e = e ?: clSetKernelArg(k, 3 + i, sizeof(cl_mem), &pictures[i]);
    const bool flat = n != PLACES && n != PICTURES;
    const size_t offset[2] = {3, 5}, size[2] = {flat ? N : 64, 64}, group[2] = {n == PLACES ? 8 : 32, 4};
    e = e ?: clEnqueueNDRangeKernel(q, k, flat ? 1 : 2, n == PLACES ? offset : NULL, size, n == PLACES || n == SUMS || n == COPIED ? group : NULL, 0, NULL, NULL);
    e = e ?: clEnqueueReadBuffer(q, to, CL_TRUE, 0, sizeof(b), b, 0, NULL, NULL);
    if (n == PICTURES) e = e ?: clEnqueueReadImage(q, pictures[1], CL_TRUE, (size_t[3]){0}, (size_t[3]){SIDE, SIDE, 1}, 0, 0, picture, 0, NULL, NULL);
    unsigned wrong = 0;
    for (uint32_t i = 0; i < N; i++) want[i] = wanted(n, i), wrong += b[i] != want[i] || (n == PICTURES && picture[i] != __builtin_bswap32(a[i]));
    printf("%d %s: error %d, %u of %u wrong%s\n", n, kinds[n], e, wrong, N, e || wrong ? "  WRONG" : "");
    for (int i = 0; wrong && i < N; i++) if (b[i] != want[i]) { printf("   %d is %x, not %x\n", i, b[i], want[i]); break; }
    for (int i = 0; i < 2; i++) if (pictures[i]) clReleaseMemObject(pictures[i]);
    clReleaseMemObject(from), clReleaseMemObject(to), clReleaseKernel(k);
    return !e && !wrong;
}
static int kernels(cl_device_id d) {
    cl_int e = 0;
    cl_context c = clCreateContext(NULL, 1, &d, NULL, NULL, &e);
    if (e) return printf("no context: %d\n", e), 1;
    cl_command_queue q = clCreateCommandQueue(c, d, 0, &e);
    cl_program p = clCreateProgramWithSource(c, 1, &source, NULL, &e);
    if (e || (e = clBuildProgram(p, 1, &d, NULL, NULL, NULL))) {
        static char log[4000];
        clGetProgramBuildInfo(p, d, CL_PROGRAM_BUILD_LOG, sizeof(log) - 1, log, NULL);
        return printf("not built: %d, %s\n", e, log), 1;
    }
    int bad = 0;
    for (int n = 0; n < KINDS; n++) if (!getenv("ONLY") || atoi(getenv("ONLY")) == n) bad += !run(c, q, p, n);
    clReleaseProgram(p), clReleaseCommandQueue(q), clReleaseContext(c);
    return bad != 0;
}
int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    for (uint32_t i = 0; i < N; i++) a[i] = i * 2654435761u;
    @autoreleasepool {
#ifndef DEVICE
        setenv("MALUM_G77_APP", "1", 0);
        if (argc < 2) return 2;
        if (!getenv("MAC")) {
            mac_id = MTLCreateSystemDefaultDevice().registryID;
            NSBundle *bundle = [NSBundle bundleWithPath:@(argv[1])];
            our_device = [bundle load] ? [[bundle.principalClass alloc] initWithAcceleratorPort:host_service()] : nil;
            if (!our_device) return printf("no plug-in\n"), 2;
            method_setImplementation(class_getInstanceMethod(object_getClass(our_device), @selector(registryID)), (IMP)as_this_mac);
        }
        argc--, argv++;
#endif
        const bool none = argc > 1 && !strcmp(argv[1], "none");
        cl_device_id d = NULL;
        cl_uint count = 0;
        const cl_int e = clGetDeviceIDs(NULL, CL_DEVICE_TYPE_GPU, 1, &d, &count);
        char name[200] = "", version[200] = "";
        if (!e && count) clGetDeviceInfo(d, CL_DEVICE_NAME, sizeof(name), name, NULL), clGetDeviceInfo(d, CL_DEVICE_VERSION, sizeof(version), version, NULL);
        printf("GPUs for OpenCL: %d, %u, %s, %s\n", e, e ? 0 : count, name, version);
        const bool found = !e && count;
        const int r = none ? (found ? 3 : 0) : found ? kernels(d) : 3;
        printf("OpenCL: %s\n", r == 0 ? "PASSED" : r == 3 && !none ? "NO GPU" : "FAILED");
#ifndef DEVICE
        if (our_device) printf("%lu jobs\n", host_jobs());
#endif
        return r;
    }
}
