// SPDX-License-Identifier: MIT
#include "iokit_host.h"
#include <unistd.h>
#include "mfv9_private.h"
#include "nir_exec.h"
#include <IOKit/IOKitLib.h>
#include <IOSurface/IOSurfaceRef.h>
#include <cstring>
#include <utility>
#include <vector>

using namespace g77;
int errors;
extern "C" int host_refuse, host_texture;
static unsigned spoil_after = ~0u; // host_spoil
int host_refuse;  // so many of the next buffers get no memory
int host_texture; // the next buffers are textures: never cleaned yet, and watched with G77_CACHE

// ---- memory: pages lie scattered, the GPU sees 'ram', the CPU its cache ----------------------------------
namespace {
constexpr u64 PageMask = 0xfff;
u64 scatter(const HostMemory::Block &b, u64 page) { // another order within every 64 pages, where 64 are there
    const u64 group = page / 64 * 64;
    return b.bytes < (group + 64) << 12 || b.bytes >= 2 << 20 ? page : group + (page % 64 * 37 + 11) % 64;
}
u64 gather(const HostMemory::Block &b, u64 page) {
    const u64 group = page / 64 * 64;
    return b.bytes < (group + 64) << 12 || b.bytes >= 2 << 20 ? page : group + ((page % 64 + 64 - 11) * 45) % 64; // 37 * 45 = 1 mod 64
}
} // namespace
void *HostMemory::gpu(u64 pa) {
    if (void *t = Memory::gpu(pa)) return t;
    auto i = blocks.upper_bound(pa);
    if (i == blocks.begin()) return nullptr;
    Block &b = *std::prev(i)->second;
    if (pa >= b.pa + b.bytes) return nullptr;
    return (coherent ? b.cpu : b.ram.data()) + (gather(b, (pa - b.pa) >> 12) << 12) + (pa & PageMask);
}
bool HostMemory::allocate(u64 bytes, Pages &out) {
    CHECK(!gpu_locked);
    auto b = std::make_unique<Block>();
    b->bytes = bytes;
    b->ram.resize(bytes);
    b->shadow.resize(bytes);
    if (posix_memalign((void **)&b->cpu, 16384, bytes)) return false;
    memset(b->cpu, 0, bytes);
    b->pa = next;
    next += (bytes + (4u << 20)) & ~(u64)((2u << 20) - 1);
    if (host_texture && watch_caches()) b->cleaned_here = b->texture = true, memset(b->shadow.data(), 0xa5, bytes - 4096); // not the last page, which holds padding
    out = {b.get(), bytes, false};
    live_bytes += bytes;
    blocks[b->pa] = std::move(b);
    return true;
}
void HostMemory::release(const Pages &p) {
    CHECK(!gpu_locked);
    Block *b = (Block *)p.object;
    if (--b->users) return; // adopted more than once
    if (b->surface) IOSurfaceUnlock((IOSurfaceRef)b->surface, 0, nullptr), CFRelease(b->surface);
    else ::free(b->cpu);
    if (!b->surface) live_bytes -= b->bytes;
    blocks.erase(b->pa);
}
bool HostMemory::import(unsigned id, Pages &out) {
    IOSurfaceRef s = coherent ? IOSurfaceLookup(id) : nullptr;
    if (!s) return false;
    IOSurfaceLock(s, 0, nullptr); // its memory stays where it is
    auto b = std::make_unique<Block>();
    b->surface = (void *)s;
    b->bytes = IOSurfaceGetAllocSize(s) & ~(u64)PageMask;
    b->cpu = (uint8_t *)IOSurfaceGetBaseAddress(s);
    b->pa = next;
    next += (b->bytes + (4u << 20)) & ~(u64)((2u << 20) - 1);
    out = {b.get(), b->bytes, true};
    blocks[b->pa] = std::move(b);
    return true;
}
u64 HostMemory::segment(const Pages &p, u64 offset, u64 *bytes) {
    Block &b = *(Block *)p.object;
    *bytes = b.bytes >= 2 << 20 ? b.bytes - offset : 4096;
    return b.pa + (scatter(b, offset >> 12) << 12);
}
// Lines the CPU wrote go to memory; then its copy is dropped, so it sees what memory holds.
void HostMemory::clean_invalidate(const Pages &p, u64 offset, u64 bytes) {
    CHECK(!gpu_locked);
    if (during_sync) during_sync();
    Block &b = *(Block *)p.object;
    synced_bytes += bytes;
    auto &n = cleans[{bytes, b.surface != nullptr}];
    n++;
    if (coherent) {
        if (watch_caches() && !b.surface) memcpy(b.shadow.data() + offset, b.cpu + offset, std::min(bytes, b.bytes - offset));
        return;
    }
    for (u64 i = offset & ~63ull; i < offset + bytes; i += 64) {
        if (memcmp(b.cpu + i, b.shadow.data() + i, 64)) memcpy(b.ram.data() + i, b.cpu + i, 64);
        if (memcmp(b.cpu + i, b.ram.data() + i, 64)) memcpy(b.cpu + i, b.ram.data() + i, 64);
        memcpy(b.shadow.data() + i, b.ram.data() + i, 64);
    }
}

// G77_CACHE=1, for a finished plug-in (coherent memory): which bytes of a buffer that the program called clean never
// left the cache. Only buffers that the program cleans itself, and textures of a test that says so (host_texture); what the GPU has written there is not known here.
bool watch_caches() {
    static const bool on = getenv("G77_CACHE");
    return on;
}
void HostMemory::look_for_unclean(const Pages &p, u64 job) {
    Block &b = *(Block *)p.object;
    if (!b.cleaned_here || b.surface) return;
    for (u64 i = 0; i < b.bytes; i += 64) {
        if (!memcmp(b.cpu + i, b.shadow.data() + i, 64)) continue;
        u64 end = i, n = 0;
        for (u64 k = i; k < b.bytes; k += 64)
            if (memcmp(b.cpu + k, b.shadow.data() + k, 64)) end = k + 64, n++;
        if (unclean++ < 60) printf("UNCLEAN job %llu: buffer of %llu bytes, %llu lines in %llu..%llu\n", job, b.bytes, n, i, end);
        return;
    }
}

void HostMemory::clean_here(const void *at, size_t bytes) {
    for (auto &[pa, b] : blocks) {
        if (at < b->cpu || at >= b->cpu + b->bytes) continue;
        const u64 first = (const uint8_t *)at - b->cpu;
        CHECK(first + bytes <= b->bytes);
        cleaned_here += bytes, b->cleaned_here = true;
        // The program has written all of it since the last job, also where the value is the one it had: the GPU may have
        // changed that line since.
        const u64 from = first & ~63ull, to = std::min((first + bytes + 63) & ~63ull, b->bytes);
        memcpy(b->ram.data() + from, b->cpu + from, to - from);
        memcpy(b->shadow.data() + from, b->cpu + from, to - from);
        return;
    }
    CHECK(!"memory that no buffer has");
}

// ---- the device ------------------------------------------------------------------------------------------
Host::Host() {
    events.to = &service;
    memory.lock_gpu();
    CHECK(gpu.start() == Gpu::Error::None);
    memory.unlock_gpu();
    CHECK(service.start());
    if (getenv("G77_GUARD")) service.guard = (u32)atoi(getenv("G77_GUARD")) << 10; // KiB without memory behind each buffer
    if (!getenv("G77_FOREIGN")) service.desktop(1); // else an ordinary program, with its limits
}
Host &host() {
    static Host &h = *new Host;
    return h;
}
__attribute__((constructor)) static void start() { host(); }

// G77_LATE=ms: the GPU is slow. Jobs run only when somebody waits for one, that one and those before it and nothing
// else, after up to so many ms. What a program takes back or writes too early is then seen in the picture.
static int late() {
    static const int ms = getenv("G77_LATE") ? atoi(getenv("G77_LATE")) : 0;
    return ms;
}
void Host::named(const u32 *handles, u32 count, u32 flags, u64 job) {
    const u32 marks = (flags & MALUM_JOB_MARKS_CLEAN ? MALUM_JOB_CLEAN : 0) | (flags & MALUM_JOB_MARKS_READS ? MALUM_JOB_READS : 0);
    for (u32 i = 0; watch_caches() && i < count; i++)
        if (Pages *p = service.pages(handles[i] & ~marks, 1)) (handles[i] & marks & MALUM_JOB_CLEAN ? ((HostMemory::Block *)p->object)->clean_by : ((HostMemory::Block *)p->object)->other_by) = job;
}
bool Host::step(unsigned slot) {
    if (!watch_caches()) return soft.step(slot);
    std::vector<std::pair<HostMemory::Block *, std::vector<uint8_t>>> before; // what the GPU writes is in memory
    for (auto &[pa, b] : memory.blocks)
        if (b->cleaned_here) before.push_back({b.get(), {b->cpu, b->cpu + b->bytes}});
    const bool moved = soft.step(slot);
    for (auto &[b, old] : before) // the CPU may have old lines of what a job writes, and nobody drops them after a job that calls it clean
        if (const u64 done = service.status(0).completed; b->texture && b->clean_by > done && b->other_by <= done && memcmp(b->cpu, old.data(), b->bytes))
            printf("UNCLEAN job %llu or before: wrote into a texture that it called clean\n", b->clean_by), b->clean_by = 0;
    for (auto &[b, old] : before)
        for (u64 i = 0; i < b->bytes; i += 64)
            if (memcmp(b->cpu + i, old.data() + i, 64)) memcpy(b->shadow.data() + i, b->cpu + i, 64);
    return moved;
}
void Host::progress_to(u64 number) {
    for (unsigned idle = 0; idle < 4;) {
        service.collect();
        if (service.status(number).done) return tell_failure();
        bool moved = step(1); // draws and kernels before the pictures
        memory.lock_gpu();
        if (soft.raw) gpu.job_interrupt(), moved = true;
        memory.unlock_gpu();
        service.collect();
        if (service.status(number).done) return tell_failure();
        moved |= step(0);
        memory.lock_gpu();
        if (soft.mmu_raw) gpu.mmu_interrupt(), moved = true;
        if (soft.raw) gpu.job_interrupt(), moved = true;
        memory.unlock_gpu();
        idle = moved ? 0 : idle + 1;
    }
    service.collect();
}
// what the kext's log says of a failed job (mt6893_gpu_client.cpp)
void Host::tell_failure() {
    Service::Failure f;
    const u64 last = service.status(0).failed_last;
    if (last == failure_told || !service.failure(last, f)) return;
    failure_told = last;
    char kind[9];
    printf("job %llu FAILED: status %#x, address %#llx (%s); buffer before it: %#llx, %llu bytes, \"%s\"%s\n", f.number, f.status, f.has_address ? f.address : 0, malum_access_name(f.access), f.near_va, f.near_bytes, malum_buffer_kind_name(f.near_kind, kind), f.near_named ? ", of this job" : "");
}
void Host::progress(bool all) {
    if (!all && late()) return service.collect();
    for (int turns = all ? 1 << 20 : rand_r(&seed) % 3; turns--;) {
        bool moved = false;
        if (all || rand_r(&seed) % 2) moved |= step(0);
        if (all || rand_r(&seed) % 2) moved |= step(1);
        memory.lock_gpu();
        if (soft.mmu_raw) gpu.mmu_interrupt(), moved = true;
        if (soft.raw && (all || rand_r(&seed) % 2)) gpu.job_interrupt(), moved = true;
        memory.unlock_gpu();
        if (all && !moved) break;
    }
    service.collect();
    tell_failure();
}

namespace {
constexpr u64 Owner = 1;
u64 most_open, most_open_at, waits, waits_all, refusals, most_memory, made, made_large;
// HOST_MEMORY=MiB: so much for all buffers. HOST_LARGEST=MiB: no larger one, as if memory was in pieces.
bool no_memory(u64 bytes) {
    static const u64 all = getenv("HOST_MEMORY") ? strtoull(getenv("HOST_MEMORY"), nullptr, 0) << 20 : ~0ull;
    static const u64 one = getenv("HOST_LARGEST") ? strtoull(getenv("HOST_LARGEST"), nullptr, 0) << 20 : ~0ull;
    const u64 now = host().memory.live_bytes + bytes;
    if (bytes > one || now > all) return refusals++, true;
    most_memory = std::max(most_memory, now);
    made += bytes, made_large += bytes >= 32u << 20;
    // HOST_ALLOCATE=US: microseconds for each MiB, as a kernel that has little free memory
    static const useconds_t slow = getenv("HOST_ALLOCATE") ? (useconds_t)atoi(getenv("HOST_ALLOCATE")) : 0;
    if (slow) usleep((useconds_t)(slow * (bytes >> 20)));
    return false;
}
kern_return_t code(Result r) {
    switch (r) {
    case Result::Ok: return kIOReturnSuccess;
    case Result::BadArgument: return kIOReturnBadArgument;
    case Result::NotFound: return kIOReturnNotFound;
    case Result::NoMemory: return kIOReturnNoMemory;
    case Result::Busy: return kIOReturnBusy;
    case Result::Offline: return kIOReturnOffline;
    default: return kIOReturnUnsupported;
    }
}
unsigned long refused;
// The job after so many others gets an address without memory, as in malum_gpu_desktop_fault: the GPU says that it has failed.
void maybe_spoil() {
    if (spoil_after != ~0u && !spoil_after--) host().service.spoil_desktop(1, 0);
}
kern_return_t call(uint32_t method, const uint64_t *in, uint32_t nin, const void *is, size_t isn, uint64_t *out, uint32_t *nout,
                   void *os, size_t *osn) {
    Host &h = host();
    method = malum_plain_method(method);
    if (late() && method == MALUM_WAIT_SEQNO) usleep(arc4random_uniform((unsigned)late() * 1000));
    std::lock_guard l(h.lock);
    u32 handle = 0, va = 0;
    u64 number = 0;
    switch (method) {
    case MALUM_GPU_INFO: {
        if (!os || *osn < sizeof(MalumGpuInfo)) return kIOReturnBadArgument;
        MalumGpuInfo i = {};
        i.board_rev = MALUM_BOARD_G77, i.hub_ident1 = MALUM_G77_SIMULATED, i.hub_ident2 = h.service.given_up() ? MALUM_G77_GIVEN_UP : 0;
        memcpy(os, &i, sizeof(i));
        return kIOReturnSuccess;
    }
    case MALUM_CREATE_BUFFER: {
        if (nin == 2 && getenv("G77_OLD_KERNEL")) return kIOReturnBadArgument;
        if (host_refuse > 0) return host_refuse--, kIOReturnNoMemory;
        const Result r = no_memory(in[0]) ? Result::NoMemory : h.service.create(in[0], Owner, handle, va, nin == 2 ? in[1] : 0);
        if (r != Result::Ok) return code(r);
        out[0] = handle, out[1] = va, out[2] = h.service.pages(handle, Owner)->bytes;
        *nout = 3;
        return kIOReturnSuccess;
    }
    case MALUM_IMPORT_SURFACE: {
        Pages p;
        if (!h.memory.import((unsigned)in[0], p)) return kIOReturnNotFound;
        const Result r = h.service.adopt(p, Owner, handle, va);
        if (r != Result::Ok) return h.memory.release(p), code(r);
        out[0] = handle, out[1] = va, out[2] = p.bytes;
        *nout = 3;
        return kIOReturnSuccess;
    }
    case MALUM_RELEASE_BUFFER: return code(h.service.destroy((u32)in[0], Owner));
    case MALUM_SYNC_BUFFER:
        if (nin == 4) return getenv("G77_OLD_KERNEL") ? kIOReturnBadArgument : kIOReturnNotFound;
        if (nin == 5) return getenv("G77_OLD_KERNEL") || getenv("G77_SHORT_JOBS") ? kIOReturnBadArgument : kIOReturnNotFound;
        if (nin == 6) return getenv("G77_OLD_KERNEL") || getenv("G77_LOCK_NO_WAIT") ? kIOReturnBadArgument : kIOReturnNotFound;
        return code(h.service.sync((u32)in[0], Owner, nin == 3 ? in[1] : 0, nin == 3 ? in[2] : 0));
    case MALUM_SUBMIT_CL2: {
        MalumQueuedClLong q; // a short request fills its beginning
        CHECK(isn == sizeof(MalumQueuedCl) || (isn > sizeof(MalumQueuedCl) && isn <= sizeof q && !getenv("G77_SHORT_JOBS")));
        memcpy(&q, is, isn);
        CHECK(isn == sizeof(MalumQueuedCl) ? q.bo_count <= MALUM_JOB_BUFFERS : isn == offsetof(MalumQueuedClLong, bo_handles) + 4 * q.bo_count);
        for (u32 i = 0; watch_caches() && q.flags & MALUM_JOB_MARKS_CLEAN && i < q.bo_count; i++)
            if (q.bo_handles[i] & MALUM_JOB_CLEAN)
                if (Pages *p = h.service.pages(q.bo_handles[i] & ~(MALUM_JOB_CLEAN | MALUM_JOB_READS), Owner)) h.memory.look_for_unclean(*p, h.service.status(0).submitted + 1);
        maybe_spoil();
        const Result r = h.service.submit(q, Owner, number);
        refused += r == Result::Offline;
        if (r == Result::Ok) h.named(q.bo_handles, q.bo_count, q.flags, number);
        h.progress(false);
        if (r != Result::Ok) return code(r);
        if (const u64 open = number - h.service.status(0).completed; open > most_open) most_open = open, most_open_at = number;
        out[0] = number;
        *nout = 1;
        return kIOReturnSuccess;
    }
    case MALUM_SUBMIT_CSD2: {
        CHECK(isn == sizeof(MalumQueuedCsd));
        maybe_spoil();
        const Result r = h.service.submit(*(const MalumQueuedCsd *)is, Owner, number);
        refused += r == Result::Offline;
        if (const auto *c = (const MalumQueuedCsd *)is; r == Result::Ok) h.named(c->bo_handles, c->bo_count, 0, number);
        h.progress(false);
        if (r != Result::Ok) return code(r);
        out[0] = number;
        *nout = 1;
        return kIOReturnSuccess;
    }
    case MALUM_WAIT_SEQNO: case MALUM_QUERY_QUEUE: {
        if (method == MALUM_WAIT_SEQNO && nin && in[0] == h.service.status(0).submitted && !h.service.status(in[0]).done) waits++;
        if (method == MALUM_WAIT_SEQNO && nin && !h.service.status(in[0]).done) waits_all++;
        if (method == MALUM_WAIT_SEQNO) late() && nin && in[0] <= h.service.status(0).submitted ? h.progress_to(in[0]) : h.progress(true);
        const Service::Status s = h.service.status(nin ? in[0] : 0);
        Service::Failure f;
        const bool why = method == MALUM_QUERY_QUEUE && nin && h.service.failure(in[0], f); // as mt6893_gpu_client.cpp
        const u64 v[MALUM_QUEUE_DETAIL_WORDS] = {s.completed, s.submitted, s.failed_last, 0, 0, 0,
                                                 why ? f.reason | (f.has_address ? (u64)MALUM_FAILF_VA << 16 : 0) : 0, why ? f.address : 0};
        const u32 most = method == MALUM_QUERY_QUEUE && nin ? (u32)MALUM_QUEUE_DETAIL_WORDS : (u32)MALUM_QUEUE_WORDS;
        for (u32 i = 0; i < *nout && i < most; i++) out[i] = v[i];
        *nout = std::min<u32>(*nout, most);
        if (method == MALUM_QUERY_QUEUE) return kIOReturnSuccess;
        if (!s.done) return in[0] > s.submitted ? kIOReturnBadArgument : kIOReturnTimeout;
        return s.failed ? kIOReturnIOError : kIOReturnSuccess;
    }
    default: return kIOReturnUnsupported;
    }
}
} // namespace

extern "C" {
// what the kernel has made since the start: bytes, and buffers of 32 MiB and more; and what there is now
void host_made(unsigned long out[3]) { std::lock_guard l(host().lock); out[0] = made, out[1] = made_large, out[2] = host().memory.live_bytes; }
unsigned long long host_failed(void) { std::lock_guard l(host().lock); return host().service.failed(); }
unsigned long host_waits(void) { std::lock_guard l(host().lock); return waits_all; } // for a job that had not ended
unsigned long host_jobs(void) { std::lock_guard l(host().lock); return host().service.status(0).submitted; }
// As the kext does it after too many failed jobs of the desktop.
void host_give_up(void) {
    Host &h = host();
    std::lock_guard l(h.lock);
    h.memory.lock_gpu(), h.gpu.halt(), h.memory.unlock_gpu(), h.service.collect();
}
// Jobs that a program sent after that.
unsigned long host_refused(void) { std::lock_guard l(host().lock); return refused; }
void host_spoil(unsigned after) { std::lock_guard l(host().lock); spoil_after = after; }
// What the program's buffers take now, and of which sizes they are.
void host_live(uint64_t *bytes, unsigned *buffers) { std::lock_guard l(host().lock); *bytes = host().memory.live_bytes, *buffers = host().service.buffers(); }
void host_sizes(void) {
    std::lock_guard l(host().lock);
    std::map<u64, unsigned> sizes;
    for (auto &[pa, b] : host().memory.blocks) sizes[b->bytes]++;
    for (auto &[bytes, n] : sizes) printf("    %u of %llu KiB\n", n, bytes >> 10);
}
void host_coherent(void) { host().memory.coherent = true; }
void host_clean_lines(const void *at, size_t bytes) { if (watch_caches()) { std::lock_guard l(host().lock); host().memory.clean_here(at, bytes); } } // from the plug-in
// Lines that were pushed count as cleaned only at the barrier: a job without one fails the picture.
static thread_local std::vector<std::pair<const void *, size_t>> pushed;
void mf_iokit_push_lines(const void *at, size_t bytes) { pushed.emplace_back(at, bytes); }
void mf_iokit_lines_done(void) { for (auto &[at, bytes] : pushed) host().memory.clean_here(at, bytes); pushed.clear(); }
kern_return_t IOConnectCallMethod(mach_port_t, uint32_t m, const uint64_t *in, uint32_t nin, const void *is, size_t isn, uint64_t *out,
                                  uint32_t *nout, void *os, size_t *osn) { return call(m, in, nin, is, isn, out, nout, os, osn); }
int host_no_windows; // a program sets it: the kernel doesn't know the window
// The client for OpenGL's window surfaces (mt6893_gl_surface.cpp): one window of 640x480, and nobody shows its pictures.
constexpr mach_port_t Windows = 0x78;
kern_return_t IOConnectCallScalarMethod(mach_port_t c, uint32_t m, const uint64_t *in, uint32_t nin, uint64_t *out, uint32_t *nout) {
    if (c == Windows) {
        if (host_no_windows) return kIOReturnNotFound;
        if (m == 100) out[0] = 640, out[1] = 480, out[2] = 4;
        return m == 7 || m == 100 || m == 101 ? kIOReturnSuccess : kIOReturnUnsupported;
    }
    uint32_t none = 0;
    return call(m, in, nin, nullptr, 0, out, nout ? nout : &none, nullptr, nullptr);
}
kern_return_t IOConnectCallStructMethod(mach_port_t, uint32_t m, const void *is, size_t isn, void *os, size_t *osn) {
    uint32_t none = 0;
    return call(m, nullptr, 0, is, isn, nullptr, &none, os, osn);
}
kern_return_t IOConnectMapMemory64(io_connect_t, uint32_t type, task_port_t, mach_vm_address_t *at, mach_vm_size_t *size, IOOptionBits) {
    std::lock_guard l(host().lock);
    Pages *p = host().service.pages(type, Owner);
    if (!p) return kIOReturnNotFound;
    p->cpu_mapped = true;
    *at = (mach_vm_address_t)((HostMemory::Block *)p->object)->cpu;
    *size = p->bytes;
    return kIOReturnSuccess;
}
kern_return_t IOConnectUnmapMemory64(io_connect_t, uint32_t, task_port_t, mach_vm_address_t) { return kIOReturnSuccess; }
io_service_t IOServiceGetMatchingService(mach_port_t, CFDictionaryRef d) { if (d) CFRelease(d); return 0x6893; }
kern_return_t IOServiceOpen(io_service_t, task_port_t, uint32_t type, io_connect_t *c) { *c = type == 0x20 ? Windows : 0x77; return kIOReturnSuccess; }
kern_return_t IOServiceClose(io_connect_t) { return kIOReturnSuccess; }
kern_return_t IOObjectRelease(io_object_t) { return kIOReturnSuccess; }
}

void host_report() {
    Host &h = host();
    printf("caches: %llu MiB cleaned by the kernel, %llu MiB in the program, for %llu jobs, up to %llu of them open (job %llu), %llu waits for the newest one\n", h.memory.synced_bytes >> 20, h.memory.cleaned_here >> 20,
           h.service.status(0).completed, most_open, most_open_at, waits);
    printf("memory: up to %llu MiB, %llu refusals\n", most_memory >> 20, refusals);
    if (getenv("G77_CLEANS")) // the kernel's cleaning by the size of the buffer, each before or after a job
        for (auto &[what, n] : h.memory.cleans) printf("cleaned: %8llu bytes%s, %llu times\n", what.first, what.second ? " of a surface" : "", n);
    printf("software GPU: %llu threadgroups, %llu vertices and %llu beside them, %llu triangles, %llu quads, %llu pixels written, tiles: %llu visited, %llu loaded, %llu stored; "
           "heap up to %llu KiB, %llu times full; %llu NIR instructions; %d complaints\n",
           h.soft.groups, h.soft.vertices, h.soft.extra_vertices, h.soft.primitives, h.soft.quads, h.soft.pixels, h.soft.tiles_visited, h.soft.tiles_loaded, h.soft.tiles_stored,
           h.soft.heap_peak >> 10, h.soft.heaps_full, h.soft.instructions, errors);
}
__attribute__((destructor)) static void report() { host_report(); fflush(stdout); if (errors) _exit(1); }
