/* SPDX-License-Identifier: MIT */
/* The accelerator service of an MT6893 without its GPU (drivers/experimental/mt6893/mt6893_accel.cpp), for running
 * MalumCpuMetal.bundle in a program on a Mac. Linked in as a library, it takes the place of IOKit's calls. */
#include <IOKit/IOKitLib.h>
#include <string.h>
#include "../../drivers/v3d71/v3d_jobs.h"
#define TAKE(name)                                                                                           \
    __attribute__((used, section("__DATA,__interpose"))) static const struct {                               \
        const void *mine, *theirs;                                                                           \
    } take_##name = {(const void *)my_##name, (const void *)name}
enum { SERVICE = 0x7777001, CONNECTION = 0x7777002, UNSUPPORTED = (int)0xe00002c7 };
unsigned cpu_service(void) {
    return SERVICE;
}
static kern_return_t my_IOServiceOpen(io_service_t s, task_port_t task, uint32_t type, io_connect_t *c) {
    if (s != SERVICE) return IOServiceOpen(s, task, type, c);
    *c = CONNECTION;
    return 0;
}
static kern_return_t my_IOServiceClose(io_connect_t c) {
    return c == CONNECTION ? 0 : IOServiceClose(c);
}
static kern_return_t my_IOConnectCallStructMethod(mach_port_t c, uint32_t m, const void *in, size_t inSize,
                                                  void *out, size_t *outSize) {
    if (c != CONNECTION) return IOConnectCallStructMethod(c, m, in, inSize, out, outSize);
    if (m != MALUM_GPU_INFO) return UNSUPPORTED;
    memset(out, 0, *outSize), ((MalumGpuInfo *)out)->board_rev = 0x6893u;
    return 0;
}
static kern_return_t my_IOConnectCallScalarMethod(mach_port_t c, uint32_t m, const uint64_t *in, uint32_t ins,
                                                  uint64_t *out, uint32_t *outs) {
    if (c != CONNECTION) return IOConnectCallScalarMethod(c, m, in, ins, out, outs);
    if (m == MALUM_QUERY_QUEUE) {
        memset(out, 0, 8 * MALUM_QUEUE_WORDS), *outs = MALUM_QUEUE_WORDS;
        return 0;
    }
    if (m == MALUM_ENABLE_DISPLAY_SWAPS && in[0] == 2) {
        out[0] = 2, *outs = 1;
        return 0;
    }
    return UNSUPPORTED;
}
static kern_return_t my_IOConnectCallMethod(mach_port_t c, uint32_t m, const uint64_t *in, uint32_t ins,
                                            const void *is, size_t isSize, uint64_t *out, uint32_t *outs,
                                            void *os, size_t *osSize) {
    return c == CONNECTION ? UNSUPPORTED
                           : IOConnectCallMethod(c, m, in, ins, is, isSize, out, outs, os, osSize);
}
TAKE(IOServiceOpen);
TAKE(IOServiceClose);
TAKE(IOConnectCallStructMethod);
TAKE(IOConnectCallScalarMethod);
TAKE(IOConnectCallMethod);
