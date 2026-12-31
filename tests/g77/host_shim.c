/* SPDX-License-Identifier: MIT */
/* The plug-in itself on the host: its IOKit calls go to the simulated GPU (iokit_host.cpp, whose functions are
 * renamed for this), everybody else's to the kernel. Loaded with the program, as only then its calls are taken over. */
#include "v3d_jobs.h"
#include <IOKit/IOKitLib.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#define SERVICE 0x6893
#define CONNECTION 0x77
#define WINDOWS 0x78 /* the client for OpenGL's window surfaces */
#define TAKE(name) __attribute__((used, section("__DATA,__interpose"))) static const struct { const void *mine, *theirs; } take_##name = {(const void *)my_##name, (const void *)name}
#define SIM(ret, name, ...) ret sim_##name(__VA_ARGS__); static ret my_##name(__VA_ARGS__)
unsigned host_service(void) { return SERVICE; }
void host_coherent(void);
__attribute__((constructor)) static void begin(void) { host_coherent(); }
/* HOST_GONE=n: the kernel gives the GPU up after n jobs */
static bool gone(uint32_t m) {
    static int jobs, last = -1;
    if (last < 0) last = getenv("HOST_GONE") ? atoi(getenv("HOST_GONE")) : 1 << 30;
    m = malum_plain_method(m);
    return (m == MALUM_SUBMIT_CL2 || m == MALUM_SUBMIT_CSD2) && __atomic_add_fetch(&jobs, 1, __ATOMIC_RELAXED) > last;
}
SIM(kern_return_t, IOConnectCallMethod, mach_port_t c, uint32_t m, const uint64_t *in, uint32_t nin, const void *is, size_t isn, uint64_t *out, uint32_t *nout, void *os, size_t *osn) {
    if (c == CONNECTION && gone(m)) return kIOReturnOffline;
    return (c == CONNECTION ? sim_IOConnectCallMethod : IOConnectCallMethod)(c, m, in, nin, is, isn, out, nout, os, osn); }
int host_failing; /* set by a program: every job that is waited for has failed, as long as it is set */
SIM(kern_return_t, IOConnectCallScalarMethod, mach_port_t c, uint32_t m, const uint64_t *in, uint32_t nin, uint64_t *out, uint32_t *nout) {
    if (c == CONNECTION && host_failing && malum_plain_method(m) == MALUM_WAIT_SEQNO) return sim_IOConnectCallScalarMethod(c, m, in, nin, out, nout), kIOReturnIOError;
    return (c == CONNECTION || c == WINDOWS ? sim_IOConnectCallScalarMethod : IOConnectCallScalarMethod)(c, m, in, nin, out, nout); }
SIM(kern_return_t, IOConnectCallStructMethod, mach_port_t c, uint32_t m, const void *is, size_t isn, void *os, size_t *osn) {
    return (c == CONNECTION ? sim_IOConnectCallStructMethod : IOConnectCallStructMethod)(c, m, is, isn, os, osn); }
SIM(kern_return_t, IOConnectMapMemory64, io_connect_t c, uint32_t t, task_port_t k, mach_vm_address_t *at, mach_vm_size_t *n, IOOptionBits o) {
    return (c == CONNECTION ? sim_IOConnectMapMemory64 : IOConnectMapMemory64)(c, t, k, at, n, o); }
SIM(kern_return_t, IOConnectUnmapMemory64, io_connect_t c, uint32_t t, task_port_t k, mach_vm_address_t at) {
    return (c == CONNECTION ? sim_IOConnectUnmapMemory64 : IOConnectUnmapMemory64)(c, t, k, at); }
SIM(kern_return_t, IOServiceOpen, io_service_t s, task_port_t k, uint32_t t, io_connect_t *c) {
    return (s == SERVICE ? sim_IOServiceOpen : IOServiceOpen)(s, k, t, c); }
SIM(kern_return_t, IOServiceClose, io_connect_t c) { return c == CONNECTION || c == WINDOWS ? KERN_SUCCESS : IOServiceClose(c); }
SIM(kern_return_t, IOObjectRelease, io_object_t o) { return o == SERVICE || o == CONNECTION ? KERN_SUCCESS : IOObjectRelease(o); }
static kern_return_t my_IORegistryEntryGetRegistryEntryID(io_registry_entry_t e, uint64_t *id) {
    if (e != SERVICE) return IORegistryEntryGetRegistryEntryID(e, id);
    return *id = 0x100006893, KERN_SUCCESS; }
static CFTypeRef my_IORegistryEntryCreateCFProperty(io_registry_entry_t e, CFStringRef k, CFAllocatorRef a, IOOptionBits o) {
    return e == SERVICE ? NULL : IORegistryEntryCreateCFProperty(e, k, a, o); }
TAKE(IOConnectCallMethod); TAKE(IOConnectCallScalarMethod); TAKE(IOConnectCallStructMethod); TAKE(IOConnectMapMemory64);
TAKE(IOConnectUnmapMemory64); TAKE(IOServiceOpen); TAKE(IOServiceClose); TAKE(IOObjectRelease);
TAKE(IORegistryEntryGetRegistryEntryID); TAKE(IORegistryEntryCreateCFProperty);

/* HOST_OFF="word word": what a diagnostic plug-in reads in /private/tmp/malum_off, for this program alone. HOST_ON: the same for malum_on */
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <unistd.h>
static const char *words(const char *path) {
    return !strcmp(path, "/private/tmp/malum_off") ? getenv("HOST_OFF") : !strcmp(path, "/private/tmp/malum_on") ? getenv("HOST_ON") : NULL;
}
static int words_file(const char *text) {
    int p[2];
    if (pipe(p)) return -1;
    write(p[1], text, strlen(text)), close(p[1]);
    return p[0];
}
static int my_open(const char *path, int flags, ...) {
    va_list a;
    va_start(a, flags);
    const int mode = flags & O_CREAT ? va_arg(a, int) : 0;
    va_end(a);
    return path && words(path) ? words_file(words(path)) : open(path, flags, mode);
}
static FILE *my_fopen(const char *path, const char *mode) {
    return path && words(path) ? fdopen(words_file(words(path)), mode) : fopen(path, mode);
}
TAKE(open); TAKE(fopen);

/* errors in the unified log, with the strings that it keeps private */
#include <dlfcn.h>
#include <os/log.h>
#include <stdio.h>
#include <string.h>
static void print_log(const void *caller, const char *format, const uint8_t *b, uint32_t size) {
    Dl_info i = {0};
    dladdr(caller, &i);
    fprintf(stderr, "log: [%s %s+%ld] %s", i.dli_fname && strrchr(i.dli_fname, '/') ? strrchr(i.dli_fname, '/') + 1 : "?", i.dli_sname ? i.dli_sname : "?", i.dli_saddr ? (long)((const char *)caller - (const char *)i.dli_saddr) : 0, format);
    for (uint32_t i = 0, at = 2; size >= 2 && i < b[1] && at + 2 <= size; i++) { /* items: type, bytes, value */
        const unsigned type = b[at] >> 4, n = b[at + 1];
        uint64_t v = 0;
        memcpy(&v, b + at + 2, n < 8 ? n : 8);
        if (type == 2 && v) fprintf(stderr, " | %s", (const char *)v); else fprintf(stderr, " | %lld", (long long)v);
        at += 2 + n;
    }
    fprintf(stderr, "\n");
}
#define LOG(name) \
    static void my_##name(void *d, os_log_t l, os_log_type_t t, const char *f, uint8_t *b, uint32_t n) { \
        if (t >= OS_LOG_TYPE_ERROR || strstr(f, "malum") || strstr(f, "encod")) print_log(__builtin_return_address(0), f, b, n); \
        name(d, l, t, f, b, n); } \
    TAKE(name)
LOG(_os_log_impl); LOG(_os_log_error_impl); LOG(_os_log_fault_impl);
/* HOST_FREE=MiB: so much memory is free in the system */
static int my_sysctlbyname(const char *name, void *out, size_t *n, void *in, size_t inn) {
    const char *mb = getenv("HOST_FREE");
    const int r = sysctlbyname(name, out, n, in, inn);
    if (!mb || r || !out || strcmp(name, "vm.page_free_count")) return r;
    uint64_t size = 0;
    size_t m = sizeof(size);
    sysctlbyname("vm.pagesize", &size, &m, NULL, 0);
    const uint32_t pages = size ? (uint32_t)((strtoull(mb, NULL, 0) << 20) / size) : 0;
    memcpy(out, &pages, sizeof(pages));
    return 0;
}
TAKE(sysctlbyname);
