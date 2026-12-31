// SPDX-License-Identifier: MIT
/* The accelerator service of the Mali-G77 and its user client: the requests of v3d_jobs.h, answered by g77_service.
 * Metal loads the plug-in that the properties name (MalumG77Metal, drivers/experimental/mali-g77/metal/build_g77_metal.py). Pictures go to the
 * display through SwapSubmit (mt6893_iomfb.cpp), as with the CPU plug-in's service (mt6893_accel.cpp); only one of the
 * two services is published.
 *
 * All clients share one GPU address space, so only WindowServer and root get past the questions about the device.
 *
 * The service, its user client and the way they are published are after Malum's drivers/v3d71/malum_v3d_service.cpp
 * (cam396, MIT) and the ROCK 5B port's rk3588_gpu_sw.cpp (pull request 57 of Project Malum) by Sven Guenther
 * (0x6e3078, MIT). */

#include "mt6893_gpu_client.hpp"
#include "mt6893_clock.hpp"
#include "mt6893_gl_client.hpp"
#include "mt6893_gpu_checks.hpp"
#include "mt6893_gpu_clock.hpp"
#include "mt6893_load_log.hpp"
#include "mt6893_safety.hpp"

#include "g77_service.hpp"
#include "malum_platform.hpp"
#include "mt6893_turn.hpp"
#include "v3d_jobs.h"
#include "v3d_service_class.hpp"
#include "vma2_kpi.hpp"

/* What <new> would declare. */
inline void *operator new(size_t, void *memory) noexcept {
    return memory;
}

namespace malum::mt6893_gpu {
namespace {

using g77::u32;
using g77::u64;

constexpr uint32_t kTablePages = 2048;        /* one for every 2 MiB of buffers, and three for each client */
constexpr uint64_t kLongestWaitUs = 10000000; /* a client cannot ask for more */
/* Of one job, after which it is stopped. Clients wait longer than that (mfv3d_iokit.c), so that a job has ended before its
 * client draws the same picture with the CPU. */
#ifndef G77_SIMULATED_SLOWER
#define G77_SIMULATED_SLOWER 60
#endif
constexpr uint64_t kJobLimitUs = 2000000, kSimulatedSlower = G77_SIMULATED_SLOWER;

/* The memory of one buffer. */
struct Block {
    IOMemoryDescriptor *memory;
    IOMemoryMap *map;   /* of a surface */
    IOSurface *surface; /* or null */
    uint8_t *at;
};

struct Memory final : g77::Platform {
    u64 entered = 0; /* when the lock was taken */
    platform::UncachedDmaRegion tables;
    u64 used[kTablePages / 64] = {};
    uint32_t search = 0;
    KernelWait *spin = nullptr;
    bool interrupts = false;

    u64 alloc() override {
        for (uint32_t n = 0; n < kTablePages / 64; ++n) {
            const uint32_t w = (search + n) % (kTablePages / 64);
            if (!~used[w]) continue;
            const auto bit = static_cast<uint32_t>(__builtin_ctzll(~used[w]));
            used[w] |= u64{1} << bit;
            search = w;
            const u64 pa = tables.phys + (w * 64 + bit) * u64{4096};
            volatile u64 *words = at(pa);
            for (uint32_t i = 0; i < 512; ++i)
                words[i] = 0;
            platform::dsb_sy();
            return pa;
        }
        return 0;
    }
    void free(u64 pa) override {
        const auto page = static_cast<uint32_t>((pa - tables.phys) / 4096);
        used[page / 64] &= ~(u64{1} << page % 64);
    }
    u64 *at(u64 pa) override { return tables.as<u64>() + (pa - tables.phys) / 8; }
    void clean(u64 *, size_t) override { platform::dsb_sy(); }

    bool allocate(u64 bytes, g77::Pages &out) override {
        const u64 size = (bytes + kHostPageSize - 1) & ~u64{kHostPageSize - 1};
        auto *block = static_cast<Block *>(kpi_IOMallocData(sizeof(Block)));
        if (!block) return false;
        auto *buffer = kpi_IOBufferMemoryDescriptor_withOptions(kIOMemoryKernelUserShared | kIODirectionInOut,
                                                                size, kHostPageSize);
        *block = {reinterpret_cast<IOMemoryDescriptor *>(buffer), nullptr, nullptr, nullptr};
        if (buffer) {
            if (kpi_IOGeneralMemoryDescriptor_prepare(block->memory, kIODirectionInOut) == kIOReturnSuccess) {
                block->at = static_cast<uint8_t *>(kpi_IOBufferMemoryDescriptor_getBytesNoCopy(buffer));
                if (block->at) {
                    kpi_bzero(block->at, size);
                    cpu_cache_clean_inv(block->at, size);
                    out = {block, size, false};
                    return true;
                }
                kpi_IOGeneralMemoryDescriptor_complete(block->memory, kIODirectionInOut);
            }
            kpi_OSObject_release(reinterpret_cast<const OSObject *>(buffer));
        }
        kpi_IOFreeData(block, sizeof(Block));
        return false;
    }
    void release(const g77::Pages &pages) override {
        auto *block = static_cast<Block *>(pages.object);
        if (block->map) kpi_OSObject_release(reinterpret_cast<const OSObject *>(block->map));
        kpi_IOGeneralMemoryDescriptor_complete(block->memory, kIODirectionInOut);
        /* a surface owns its descriptor */
        kpi_OSObject_release(block->surface ? reinterpret_cast<const OSObject *>(block->surface)
                                            : reinterpret_cast<const OSObject *>(block->memory));
        kpi_IOFreeData(block, sizeof(Block));
    }
    u64 segment(const g77::Pages &pages, u64 offset, u64 *bytes) override {
        IOByteCount length = 0;
        const u64 pa = kpi_IOGeneralMemoryDescriptor_getPhysicalSegment(
            static_cast<Block *>(pages.object)->memory, offset, &length, 0u);
        *bytes = length & ~u64{4095};
        return pa;
    }
    uint64_t cleaning_us = 0; /* since the start; under the client lock, like every call that cleans */
    void clean_invalidate(const g77::Pages &pages, u64 offset, u64 bytes) override {
        const uint64_t begin = now_usec();
        cpu_cache_clean_inv(static_cast<Block *>(pages.object)->at + offset, bytes);
        cleaning_us += now_usec() - begin;
    }
    void lock_gpu() override {
        const bool held = spin->lock();
        interrupts = held;
        entered = now_usec();
    }
    void unlock_gpu() override {
        accelerator_account(entered);
        spin->unlock(interrupts);
    }
    void sleep_ms() override { kpi_IOSleep(1); }
};

constexpr u64 kTurnOwner = 1; /* owners, no addresses of clients */
[[maybe_unused]] constexpr u64 kTester = 2;

struct Accelerator {
    ClientHardware hardware;
    Memory memory;
    g77::Service service;
    DeviceInterrupt wake{};
    IOLock *lock = nullptr;
    IOSurfaceRoot *surfaces = nullptr;
    u64 failure_told = 0;
    u32 resets_told = 0;
    bool stopping = false, given_up = false, clock_lost = false;
    bool ended = false; /* a whole job has, since the last interrupt that woke the worker */
    struct {
        u64 seen, total_us, any_us, vertex_us, fragment_us, held_us, longest_us;
        bool vertex, fragment;
    } load{}; /* under the GPU's lock */
    u64 jobs_told = 0, failed_told = 0;
    /* Programs' calls that queue a job, since the last report; under the lock. wait_us: for the lock */
    struct {
        u64 calls, us, wait_us, cleaning_us;
    } queued{};
    g77::Service::Cleaned cleaned_told = {};
    u64 cleaning_told = 0;
    u32 early_told = 0, early_lines = 0, faults_made = 0;
    struct {
        u64 owner;
        char name[20];
    } names[32] = {}; /* of the last clients. Here, as the kext has little room for static data */
    uint32_t name_next = 0;
    /* The last failed jobs. Each report repeats them: only the end of the console outlives a restart. */
    struct Failed {
        g77::Service::Failure what;
        char name[20];
        u32 seconds;
    } failures[3] = {};
    uint32_t failure_count = 0;

    explicit Accelerator(const ClientHardware &h) : hardware(h), service(*h.gpu, memory) {
        memory.spin = h.lock;
    }
};
Accelerator *g;

struct Locked {
    Locked() { kpi_IOLockLock(g->lock); }
    ~Locked() { kpi_IOLockUnlock(g->lock); }
    Locked(const Locked &) = delete;
};

/* Whose client it is, for the log. Under the lock. */
const char *name_of(u64 owner) noexcept {
    for (uint32_t i = 1; i <= 32; i++) /* the newest first: an address can come again */
        if (const auto &n = g->names[(g->name_next - i) % 32]; n.owner == owner && owner) return n.name;
    return "?";
}

/* WindowServer's clients are older than the last 32, so their names are gone when it matters. */
const char *name_of(const g77::Service::Failure &f) noexcept {
    const char *name = name_of(f.owner);
    return *name == '?' && f.desktop ? "the desktop" : name;
}

[[gnu::cold, gnu::noinline]] void tell_reset(const g77::Gpu::BringUp &b) noexcept {
    mt6893_gpu::log_bring_up([](auto... a) { klog(a...); }, "[MT6893-GPU] last reset", b);
}

bool no_more_opengl() noexcept;

/* Takes ended jobs back, tells who waits for them, and looks after a GPU that hangs. */
void worker(void *) noexcept {
    bool gone = false;
    for (;;) {
        const uint32_t ticket = g->wake.ticket();
        bool busy = false;
        {
            const Locked l;
            g->memory.lock_gpu();
            if (!g->hardware.interrupts) g->hardware.poll();
            g->hardware.gpu->watch(now_usec(),
                                   g->hardware.simulated ? kJobLimitUs * kSimulatedSlower : kJobLimitUs);
            const u32 resets = g->hardware.gpu->resets();
            const bool stuck = g->hardware.gpu->stuck();
            g77::Gpu::BringUp done;
            if (resets != g->resets_told) done = g->hardware.gpu->last_bring_up();
            g->memory.unlock_gpu();
            if (resets != g->resets_told) {
                klog("[MT6893-GPU] reset %u because of a hang%s\n", resets,
                     stuck ? ": the GPU did NOT react. Its memory is kept" : "");
                tell_reset(done);
                g->resets_told = resets;
            }
            if (g->service.work_to_collect()) {
                g->service.collect();
                kpi_IOLockWakeup(g->lock, g, false);
            }
            busy = g->service.busy();
            const u64 last = g->service.status(0).failed_last;
            g77::Service::Failure f;
            if (last != g->failure_told && g->service.failure(last, f)) {
                char kind[9];
                klog("[MT6893-GPU] job %llu FAILED: %s, status %#x, address %#llx (%s), of %s; buffer before "
                     "it: "
                     "%#llx, %llu bytes, \"%s\"%s\n",
                     f.number, malum_fail_name(f.reason), f.status, f.has_address ? f.address : 0u,
                     malum_access_name(f.access), name_of(f), f.near_va, f.near_bytes,
                     malum_buffer_kind_name(f.near_kind, kind), f.near_named ? ", of this job" : "");
                if (f.gone_bytes)
                    klog("[MT6893-GPU] job %llu: the address was in a buffer that went away %llu jobs "
                         "before: %#llx, %llu bytes\n",
                         f.number, f.gone_jobs, f.gone_va, f.gone_bytes);
                g77::Service::Gone old;
                for (u32 n = 0; n < 12u && !f.gone_bytes && g->service.gone(f.owner, n, old); ++n)
                    klog("[MT6893-GPU] job %llu: went away: %#llx, %llu bytes, after job %llu\n", f.number,
                         old.va, old.bytes, old.job);
                auto &kept = g->failures[g->failure_count++ % 3u];
                kept.what = f;
                kept.seconds = static_cast<u32>(now_usec() / 1000000u);
                const char *name = name_of(f);
                for (uint32_t i = 0; i < sizeof(kept.name); i++) {
                    kept.name[i] = i + 1u < sizeof(kept.name) ? *name : '\0';
                    if (*name) name++;
                }
                g->failure_told = last;
            }
            if (const u64 at = g->hardware.desktop_fault;
                at && g->faults_made < 2u && now_usec() / 1000000u >= at + 120u * g->faults_made) {
                ++g->faults_made;
                klog("[MT6893-GPU] TEST: the desktop's next 4 jobs fail on purpose, round %u\n", g->faults_made);
                g->service.spoil_desktop(4u, kTurnOwner);
            }
            /* Test programs never hang the GPU or let a job fail on purpose: nothing runs after the first one. A display
             * that has seen too many goes on with the CPU: the plug-in is told Offline from now on. */
            const bool enough =
                (g->hardware.failures && g->service.desktop_failed() >= g->hardware.failures) ||
                (g->hardware.tests_only && resets);
            if ((enough || stuck || g->clock_lost) && !g->given_up) {
                g->given_up = true;
                g->memory.lock_gpu();
                const bool quiet = g->hardware.gpu->halt();
                const g77::Gpu::BringUp off = g->hardware.gpu->last_bring_up();
                g->memory.unlock_gpu();
                klog("[MT6893-GPU] %s, the GPU is %s\n",
                     g->hardware.tests_only ? "tests STOPPED" : "GIVEN UP, the CPU draws",
                     quiet ? "reset and off" : "STILL RUNNING");
                tell_reset(off);
                g->service.collect();
                kpi_IOLockWakeup(g->lock, g, false);
            }
        }
        if (!gone && g->service.given_up()) gone = no_more_opengl();
        if (busy && !g->hardware.interrupts)
            kpi_IOSleep(1);
        else
            (void)g->wake.sleep(ticket, busy ? 10000u : 1000000u);
    }
}

/* ---- the user client ---- */

struct Client {
    task_t task;
    bool allowed;
};
constexpr uint32_t kNodeBytes = kpi::kSizeIOService;
constexpr uint32_t kClientState = (kpi::kSizeIOUserClient + 15u) & ~15u,
                   kClientBytes = kClientState + sizeof(Client);
constexpr uint32_t kServiceBytes =
    kpi::kSizeIOGPU > kpi::kSizeIOAccelerator ? kpi::kSizeIOGPU : kpi::kSizeIOAccelerator;
constexpr char kClientName[] = "IOAccelG77UserClient"; /* sandboxes allow clients by the prefix IOAccel */

v3d_svc::ServiceClass<kNodeBytes> g_node{};
v3d_svc::ServiceClass<kServiceBytes> g_service{};
v3d_svc::ServiceClass<kClientBytes> g_clients{};
v3d_svc::Publication g_live{};
void (*g_client_base_dtor)(void *) = nullptr;

const OSMetaClass *node_meta(const void *) noexcept {
    return g_node.type.as_meta();
}
const OSMetaClass *service_meta(const void *) noexcept {
    return g_service.type.as_meta();
}
const OSMetaClass *client_meta(const void *) noexcept {
    return g_clients.type.as_meta();
}
OSObject *no_alloc(const OSMetaClass *) noexcept {
    return nullptr;
}
void never_freed(void *) noexcept {}

Client &client(void *self) noexcept {
    return *reinterpret_cast<Client *>(static_cast<uint8_t *>(self) + kClientState);
}
u64 owner(const void *self) noexcept {
    return reinterpret_cast<uintptr_t>(self);
}

/* Who asks for a client. malum_gpu_apps: 1 lets the programs named here in as well, 2 every program. */
enum class Who { Nobody, Program, WindowServer };
/* The programs of malum_gpu_apps=1; the kernel knows 16 letters of a name. A program that starts again and again
 * probably dies of what it gets here. It then goes on without the GPU, as if this driver was not there. */
struct Named {
    const char *name;
    task_t last = nullptr;
    uint32_t starts = 0;
    uint64_t since_us = 0;
    bool refused = false;
};
constexpr uint32_t kStarts = 5;
constexpr uint64_t kStartsUs = 180'000'000u;
Named g_named[] = {{"Activity Monitor"}, {"System Settings"}, {"iconservicesagen"}};

bool let_in(Named &n, task_t task) noexcept {
    const Locked l;
    if (n.refused || n.last == task) return !n.refused; /* one process opens several */
    const uint64_t now = now_usec();
    if (!n.starts || now - n.since_us > kStartsUs) n.starts = 0, n.since_us = now;
    n.last = task;
    n.refused = ++n.starts > kStarts;
    klog("[MT6893-GPU] %s %s\n", n.name,
         n.refused ? "starts again and again: no GPU for it any more" : "may use the GPU");
    return !n.refused;
}

Who who_asks(task_t task) noexcept {
    const uint32_t uid = kpi_kauth_getuid();
    if (g->hardware.tests_only) return uid == 0u ? Who::Program : Who::Nobody;
    char name[32]{};
    kpi_proc_selfname(name, sizeof(name));
    const auto is = [&](const char *expected) {
        size_t i = 0;
        while (name[i] && name[i] == expected[i])
            ++i;
        return name[i] == expected[i];
    };
    if (uid == 88u && is("WindowServer")) return Who::WindowServer;
    if (uid == 0u) return Who::Program;
    int apps = 0; /* a number is stored as 32 bits, whatever the buffer */
    if (!kpi_PE_parse_boot_argn("malum_gpu_apps", &apps, sizeof(apps))) return Who::Nobody;
    char full[32];
    mem_copy(full, name, sizeof(full));
    name[16] = 0; /* names here have 16 letters at most, macOS may give more */
    for (Named &n : g_named)
        if (apps > 0 && is(n.name)) return let_in(n, task) ? Who::Program : Who::Nobody;
    static uint32_t s_told;
    if (apps != 2 && __atomic_fetch_add(&s_told, 1u, __ATOMIC_RELAXED) < 40u)
        klog("[MT6893-GPU] no GPU for '%s' (user %u)\n", full, uid);
    return apps == 2 ? Who::Program : Who::Nobody;
}

IOReturn code(g77::Result r) noexcept {
    switch (r) {
    case g77::Result::Ok:
        return kIOReturnSuccess;
    case g77::Result::BadArgument:
        return kIOReturnBadArgument;
    case g77::Result::NotFound:
        return kIOReturnNotFound;
    case g77::Result::NoMemory:
        return kIOReturnNoMemory;
    case g77::Result::Busy:
        return kIOReturnBusy;
    case g77::Result::Offline:
        return kIOReturnOffline;
    default:
        return kIOReturnUnsupported;
    }
}

void forget(const void *self) noexcept {
    const Locked l;
    g->service.owner_gone(owner(self));
}
void client_destroy(void *self) noexcept {
    forget(self);
    if (g_client_base_dtor) g_client_base_dtor(self);
}
void client_delete(void *self) noexcept {
    client_destroy(self);
    kpi_IOFreeData(self, kClientBytes);
}
IOReturn client_close(void *self) noexcept {
    forget(self);
    (void)kpi_IOService_terminate(static_cast<IOService *>(self), 0u);
    return kIOReturnSuccess;
}

IOReturn client_memory(void *self, uint32_t type, IOOptionBits *options,
                       IOMemoryDescriptor **memory) noexcept {
    if (!memory) return kIOReturnBadArgument;
    const Locked l;
    g77::Pages *pages = g->service.pages(type, owner(self));
    if (!pages || static_cast<Block *>(pages->object)->surface) return kIOReturnNotFound;
    pages->cpu_mapped = true;
    *memory = static_cast<Block *>(pages->object)->memory;
    kpi_OSObject_retain(reinterpret_cast<const OSObject *>(*memory));
    if (options) *options = kIOMapCopybackCache;
    return kIOReturnSuccess;
}

/* The lock is held. */
IOReturn import_surface(void *self, uint32_t id, u32 &handle, u32 &va, u64 &bytes) noexcept {
    if (!g->surfaces) {
        OSDictionary *match = kpi_IOService_serviceMatching("IOSurfaceRoot", nullptr);
        if (!match) return kIOReturnNoMemory;
        g->surfaces = reinterpret_cast<IOSurfaceRoot *>(kpi_IOService_copyMatchingService(match));
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(match));
        if (!g->surfaces) return kIOReturnNotReady;
    }
    auto *surface = kpi_IOSurfaceRoot_lookupSurface(g->surfaces, id, client(self).task);
    if (!surface) return kIOReturnNotFound;
    auto *memory = kpi_IOSurface_getMemoryDescriptor(surface);
    auto *block = memory ? static_cast<Block *>(kpi_IOMallocData(sizeof(Block))) : nullptr;
    if (!block || kpi_IOGeneralMemoryDescriptor_prepare(memory, kIODirectionInOut) != kIOReturnSuccess) {
        if (block) kpi_IOFreeData(block, sizeof(Block));
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(surface));
        return kIOReturnNoMemory;
    }
    auto *map = kpi_IOMemoryDescriptor_map(memory, 0u);
    *block = {memory, map, surface,
              map ? reinterpret_cast<uint8_t *>(kpi_IOMemoryMap_getVirtualAddress(map)) : nullptr};
    bytes = kpi_IOMemoryDescriptor_getLength(memory) & ~u64{4095};
    const g77::Pages pages{block, bytes, true, surface};
    g77::Result r = g77::Result::NoMemory;
    if (block->at) r = g->service.adopt(pages, owner(self), handle, va);
    if (r != g77::Result::Ok && r != g77::Result::Offline) g->memory.release(pages);
    return code(r);
}

/* malum_lock_waits: 0 leaves IOSurfaceLock as macOS has it, to compare. */
bool lock_waits() noexcept {
    static int known; /* 1: yes, 2: no */
    int k = __atomic_load_n(&known, __ATOMIC_RELAXED);
    if (!k) {
        uint32_t wanted = 1;
        if (!kpi_PE_parse_boot_argn("malum_lock_waits", &wanted, sizeof(wanted))) wanted = 1;
        k = wanted ? 1 : 2;
        __atomic_store_n(&known, k, __ATOMIC_RELAXED);
    }
    return k == 1;
}

/* The lock is held on entry and on return. */
IOReturn wait(u64 number, u64 us, g77::Service::Status &status) noexcept {
    if (us > kLongestWaitUs) us = kLongestWaitUs;
    if (g->hardware.simulated) us *= kSimulatedSlower;
    uint64_t now = 0, delta = 0;
    kpi_clock_get_uptime(&now);
    kpi_nanoseconds_to_absolutetime(us * 1000, &delta);
    const uint64_t end = now + delta;
    for (;;) {
        status = g->service.status(number);
        if (status.done) return status.failed ? kIOReturnIOError : kIOReturnSuccess;
        if (number > status.submitted) return kIOReturnBadArgument;
        kpi_clock_get_uptime(&now);
        if (now >= end) return static_cast<IOReturn>(0xe00002d6U); /* kIOReturnTimeout */
        (void)kpi_IOLockSleepDeadline(g->lock, g, end, kThreadUnint);
    }
}

template <class Record>
IOReturn submit(void *self, IOExternalMethodArguments &a, uint32_t bytes = sizeof(Record)) noexcept {
    if (!a.structureInput || a.structureInputSize != bytes || !a.scalarOutput || a.scalarOutputCount < 1u)
        return kIOReturnBadArgument;
    Record record;
    mem_copy(&record, a.structureInput, bytes);
    u64 number = 0;
    g77::Result r = g77::Result::Offline;
    bool wake = false;
    const uint64_t called = now_usec();
    {
        const Locked l;
        const uint64_t entered = now_usec(), cleaning = g->memory.cleaning_us;
        const bool idle = !g->service.busy();
        if (!g->stopping) r = g->service.submit(record, owner(self), number);
        /* A worker that knows of an unfinished job looks after the queue by itself: at its end, and every 10 ms. Woken for
         * each job, it would only take the lock that the program needs for its next one. */
        wake = idle || !g->hardware.interrupts || g->service.work_to_collect();
        ++g->queued.calls;
        g->queued.us += now_usec() - called;
        g->queued.wait_us += entered - called;
        g->queued.cleaning_us += g->memory.cleaning_us - cleaning;
    }
    if (r != g77::Result::Ok) return code(r);
    if (wake) g->wake.signal();
    clock_wake(); /* also when the worker need not wake: the clock sleeps on its own */
    a.scalarOutput[0] = number;
    a.scalarOutputCount = 1u;
    return kIOReturnSuccess;
}

/* More than MALUM_JOB_BUFFERS buffers: only as many handles as there are. */
IOReturn submit_long(void *self, IOExternalMethodArguments &a) noexcept {
    MalumQueuedCl head; /* up to and with bo_count the same */
    mem_copy(&head, a.structureInput, sizeof(head));
    if (head.bo_count <= MALUM_JOB_BUFFERS || head.bo_count > MALUM_JOB_BUFFERS_LONG)
        return kIOReturnBadArgument;
    return submit<MalumQueuedClLong>(
        self, a,
        static_cast<uint32_t>(__builtin_offsetof(MalumQueuedClLong, bo_handles)) + 4u * head.bo_count);
}

IOReturn answer_buffer(IOExternalMethodArguments &a, u32 handle, u32 va, u64 bytes) noexcept {
    a.scalarOutput[0] = handle;
    a.scalarOutput[1] = va;
    a.scalarOutput[2] = bytes;
    a.scalarOutputCount = 3u;
    return kIOReturnSuccess;
}

IOReturn client_method(void *self, uint32_t method, IOExternalMethodArguments *args,
                       IOExternalMethodDispatch *, OSObject *, void *) noexcept {
    if (!args) return kIOReturnBadArgument;
    IOExternalMethodArguments &a = *args;
    method = malum_plain_method(method);
    if (method == MALUM_GPU_INFO) {
        if (!a.structureOutput || a.structureOutputSize < sizeof(MalumGpuInfo)) return kIOReturnBadArgument;
        auto *info = static_cast<MalumGpuInfo *>(a.structureOutput);
        mem_zero(info, sizeof(*info)); /* no V3D */
        info->board_rev = MALUM_BOARD_G77;
        info->hub_ident0 = g->hardware.gpu->info().id;
        info->hub_ident1 = g->hardware.simulated ? uint32_t{MALUM_G77_SIMULATED} : 0u;
        const Locked l;
        info->hub_ident2 = g->service.given_up() ? uint32_t{MALUM_G77_GIVEN_UP} : 0u;
        a.structureOutputSize = sizeof(*info);
        return kIOReturnSuccess;
    }
    const uint64_t *in = a.scalarInput;
    const uint32_t count = in ? a.scalarInputCount : 0u;
    if (method != MALUM_QUERY_QUEUE && !client(self).allowed) return kIOReturnNotPrivileged;
    switch (method) {
    case MALUM_CREATE_BUFFER: {
        if ((count != 1u && count != 2u) || !a.scalarOutput || a.scalarOutputCount < 3u)
            return kIOReturnBadArgument;
        u32 handle = 0, va = 0;
        const Locked l;
        const g77::Result r = g->service.create(in[0], owner(self), handle, va, count == 2u ? in[1] : 0u);
        if (r != g77::Result::Ok) return code(r);
        return answer_buffer(a, handle, va, g->service.pages(handle, owner(self))->bytes);
    }
    case MALUM_IMPORT_SURFACE: {
        if (count != 1u || in[0] > UINT32_MAX || !a.scalarOutput || a.scalarOutputCount < 3u)
            return kIOReturnBadArgument;
        u32 handle = 0, va = 0;
        u64 bytes = 0;
        const Locked l;
        const IOReturn r = import_surface(self, static_cast<uint32_t>(in[0]), handle, va, bytes);
        return r == kIOReturnSuccess ? answer_buffer(a, handle, va, bytes) : r;
    }
    case MALUM_RELEASE_BUFFER: {
        if (count != 1u || in[0] > UINT32_MAX) return kIOReturnBadArgument;
        const Locked l;
        return code(g->service.destroy(static_cast<u32>(in[0]), owner(self)));
    }
    case MALUM_SYNC_BUFFER: {
        const bool range = count == 3u;
        if (count == 4u) return kIOReturnNotFound; /* MALUM_JOB_MARKS_CLEAN is known here */
        if (count == 5u) return kIOReturnNotFound; /* and so is MalumQueuedClLong */
        if (count == 6u) { /* the program relies on a surface's lock that waits for its jobs (surface_lock) */
            if (!lock_waits()) return kIOReturnBadArgument;
            const Locked l;
            return g->service.relies_on_lock(owner(self)) == g77::Result::Ok ? kIOReturnNotFound
                                                                             : kIOReturnBadArgument;
        }
        if ((count != 1u && !range) || in[0] > UINT32_MAX || (range && !in[2])) return kIOReturnBadArgument;
        const Locked l;
        return code(
            g->service.sync(static_cast<u32>(in[0]), owner(self), range ? in[1] : 0u, range ? in[2] : 0u));
    }
    case MALUM_SUBMIT_CL2:
        return a.structureInput && a.structureInputSize > sizeof(MalumQueuedCl)
                   ? submit_long(self, a)
                   : submit<MalumQueuedCl>(self, a);
    case MALUM_SUBMIT_CSD2:
        return submit<MalumQueuedCsd>(self, a);
    case MALUM_WAIT_SEQNO:
    case MALUM_QUERY_QUEUE: {
        const bool waits = method == MALUM_WAIT_SEQNO;
        if (waits ? count != 2u && count != 3u : count > 1u) return kIOReturnBadArgument;
        g77::Service::Status s{};
        g77::Service::Failure f{};
        IOReturn result = kIOReturnSuccess;
        bool failed = false;
        {
            const Locked l;
            if (waits)
                result = wait(in[0], in[1], s);
            else
                s = g->service.status(0);
            if (!waits && count) failed = g->service.failure(in[0], f);
        }
        const u64 words[MALUM_QUEUE_DETAIL_WORDS] = {
            s.completed,
            s.submitted,
            s.failed_last,
            0u,
            s.submitted - s.completed,
            0u,
            failed ? f.reason | (f.has_address ? u64{MALUM_FAILF_VA} << 16 : 0u) : 0u,
            failed ? f.address : 0u};
        const uint32_t most =
            !waits && count ? uint32_t{MALUM_QUEUE_DETAIL_WORDS} : uint32_t{MALUM_QUEUE_WORDS};
        if (!a.scalarOutput) a.scalarOutputCount = 0u;
        if (a.scalarOutputCount > most) a.scalarOutputCount = most;
        for (uint32_t i = 0; i < a.scalarOutputCount; ++i)
            a.scalarOutput[i] = words[i];
        return result;
    }
    case MALUM_COUNT_DRAWS: { /* for the load report; about once a second */
        if (count != load_log::kDraws) return kIOReturnBadArgument;
        const uint64_t draws[load_log::kDraws] = {in[0], in[1], in[2], in[3]};
        load_log::count_draws(draws);
        return kIOReturnSuccess;
    }
    case MALUM_FAN_TEST: {
        if (kpi_kauth_getuid() != 0u) return kIOReturnNotPrivileged;
        if (count > 1u || !a.scalarOutput || a.scalarOutputCount < MALUM_FAN_WORDS)
            return kIOReturnBadArgument;
        if (count && (in[0] > 100u || !mt6893_safety::test_fan(static_cast<uint32_t>(in[0]))))
            return kIOReturnBadArgument;
        const mt6893_safety::Reading r = mt6893_safety::last_reading();
        const mt6893_clock::State c = mt6893_clock::state();
        uint32_t mhz[3] = {c.mhz[0], c.mhz[1], c.mhz[2]};
        (void)mt6893_clock::now_mhz(mhz);
        const auto word = [](int32_t v) { return static_cast<uint64_t>(static_cast<int64_t>(v)); };
        const uint64_t words[MALUM_FAN_WORDS] = {r.duty,
                                                 word(r.soc_mc),
                                                 word(r.board_mc),
                                                 mhz[0],
                                                 mhz[1],
                                                 mhz[2],
                                                 c.why,
                                                 word(r.mv),
                                                 word(r.ma),
                                                 c.runs && r.protects && !r.stopping && r.soc_ok &&
                                                     r.board_ok && r.exact && r.fast && r.battery_ok,
                                                 r.now_ms - r.at_ms};
        for (uint32_t i = 0; i < MALUM_FAN_WORDS; ++i)
            a.scalarOutput[i] = words[i];
        a.scalarOutputCount = MALUM_FAN_WORDS;
        return kIOReturnSuccess;
    }
    case MALUM_ENABLE_DISPLAY_SWAPS: /* version 2 -> 2: SwapSubmit names the surface to show */
        if (count != 1u || !a.scalarOutput || a.scalarOutputCount < 1u) return kIOReturnBadArgument;
        if (in[0] != 2u) return kIOReturnUnsupported;
        a.scalarOutput[0] = 2u;
        a.scalarOutputCount = 1u;
        return kIOReturnSuccess;
    default:
        return kIOReturnUnsupported;
    }
}

constexpr char kOpenGLRenderer[] = "IOGLBundleName";

/* malum_gpu_gl=1: programs that use Apple's OpenGL draw with the GPU. 0, or not given: with the CPU. */
bool opengl() noexcept {
    static const bool on = [] {
        uint64_t wanted = 0u;
        return kpi_PE_parse_boot_argn("malum_gpu_gl", &wanted, sizeof(wanted)) && wanted == 1u &&
               !g->hardware.tests_only && mt6893_gl::surface_client_ready();
    }();
    return on;
}

/* Programs get no Metal device once the GPU was given up. Apple's OpenGL renderer ends a program without one, and
 * without its name OpenGL draws with the CPU. Programs that have loaded it keep it. False: not published yet. */
bool no_more_opengl() noexcept {
    IOService *service = g_live.current();
    if (service && opengl()) kpi_IORegistryEntry_removeProp(service, kOpenGLRenderer);
    return service != nullptr;
}

IOReturn new_client5(void *self, task_t task, void *security, uint32_t type, OSDictionary *properties,
                     IOUserClient **reply) noexcept {
    if (task && type == mt6893_gl::kClientType && opengl())
        return mt6893_gl::open_surface_client(static_cast<IOService *>(self), task, security, type, properties,
                                              reply);
    if (!task || type != 0u) return kIOReturnBadArgument;
    if (g->hardware.tests_only) {
        char name[32]{};
        kpi_proc_selfname(name, sizeof(name));
        client_opens(name);
    }
    return g_clients.open(static_cast<IOService *>(self), reply, [&](IOService *made) {
        const Who who = who_asks(task);
        client(made) = {task, who != Who::Nobody};
        if (who != Who::Nobody) {
            const Locked l;
            auto &n = g->names[g->name_next++ % 32];
            n = {.owner = owner(made), .name = {}};
            kpi_proc_selfname(n.name, sizeof(n.name));
            if (who == Who::WindowServer) g->service.desktop(owner(made));
        }
        return kpi_IOUserClient_initWithTask4(made, task, security, type, properties);
    });
}
IOReturn new_client4(void *self, task_t task, void *security, uint32_t type, IOUserClient **reply) noexcept {
    return new_client5(self, task, security, type, nullptr, reply);
}

/* ---- publication, as in mt6893_accel.cpp ---- */

bool publish_under(IOService *node, IOService *parent) noexcept {
    if (!kpi_IOService_attach(node, parent)) return false;
    if (!kpi_IOService_start(node, parent)) {
        kpi_IOService_detach(node, parent);
        return false;
    }
    kpi_IOService_registerService(node, 0u);
    return true;
}

IOService *publish() noexcept {
    if (kpi_OSKextLoadKextWithIdentifier("com.apple.iokit.IOGPUFamily") != 0) return nullptr;
    void *module = kpi_OSMetaClass_preModLoad("com.apple.driver.FairPlayIOKit");
    const bool ok =
        g_node.type.init("MalumG77SGXNode", &kpi_gMetaClass_IOService, kNodeBytes, no_alloc) &&
        g_clients.type.init(kClientName, &kpi_gMetaClass_IOUserClient, kClientBytes, no_alloc) &&
        g_service.type.init("MalumG77Accelerator", &kpi_gMetaClass_IOGPU, kServiceBytes, no_alloc);
    if (module) kpi_OSMetaClass_postModLoad(module);
    if (!ok ||
        !g_node.prepare(kpi_vtable_IOService, kpi::kVtableSlotsIOService,
                        [](uint64_t *v) {
                            set_vslot(v, kpi::kSlotDtorD1, never_freed);
                            set_vslot(v, kpi::kSlotDtorD0, never_freed);
                            set_vslot(v, kpi::kSlotGetMetaClass, node_meta);
                        }) ||
        !g_clients.prepare(kpi_vtable_IOUserClient, kpi::kVtableSlotsIOUserClient,
                           [](uint64_t *v) {
                               g_client_base_dtor = reinterpret_cast<void (*)(void *)>(v[kpi::kSlotDtorD1]);
                               set_vslot(v, kpi::kSlotDtorD1, client_destroy);
                               set_vslot(v, kpi::kSlotDtorD0, client_delete);
                               set_vslot(v, kpi::kSlotGetMetaClass, client_meta);
                               set_vslot(v, kpi::kSlotUCClientClose, client_close);
                               set_vslot(v, kpi::kSlotUCClientMemoryForType, client_memory);
                               set_vslot(v, kpi::kSlotUCExternalMethod, client_method);
                           }) ||
        !g_service.prepare(kpi_vtable_IOGPU, kpi::kVtableSlotsIOGPU, [](uint64_t *v) {
            set_vslot(v, kpi::kSlotDtorD1, never_freed);
            set_vslot(v, kpi::kSlotDtorD0, never_freed);
            set_vslot(v, kpi::kSlotGetMetaClass, service_meta);
            set_vslot(v, kpi::kSlotNewUserClient4, new_client4);
            set_vslot(v, kpi::kSlotNewUserClient5, new_client5);
        }))
        return nullptr;

    IOService *service = g_service.create(kpi_IOGPU_ctor), *node = g_node.create(kpi_IOService_ctor);
    IOService *resources = kpi_IOService_getResourceService();
    if (!service || !node || !resources || !kpi_IOService_init(service, nullptr) ||
        !kpi_IOService_init(node, nullptr))
        return nullptr;
    const auto cores = static_cast<uint32_t>(__builtin_popcount(g->hardware.gpu->info().shader));
    /* The node "sgx" is where Apple's tools look for the number of GPU cores. */
    kpi_IORegistryEntry_setName(node, "sgx", nullptr);
    kpi_IORegistryEntry_setPropStr(node, "device_type", "sgx");
    kpi_IORegistryEntry_setPropU64(node, "gpu-core-count", cores, 32u);

    kpi_IORegistryEntry_setName(service, "MalumG77Accelerator", nullptr);
    const struct {
        const char *key, *value;
    } texts[] = {{"IOClass", "MalumG77Accelerator"},
                 {"IOMatchCategory", "IOAccelerator"},
                 {"IOUserClientClass", kClientName},
                 {"model", g->hardware.simulated ? "Mali-G77 (simulated)" : "Mali-G77"}};
    for (const auto &t : texts)
        kpi_IORegistryEntry_setPropStr(service, t.key, t.value);
    if (!g->hardware.tests_only) {
        kpi_IORegistryEntry_setPropStr(service, "MetalPluginName", "MalumG77Metal");
        kpi_IORegistryEntry_setPropStr(service, "MetalPluginClassName", "MalumV3DMTLDevice");
        /* Apple's OpenGL that draws with Metal. Without the name OpenGL finds no GPU here, and Apple's own CPU renderer
         * draws. OpenCL looks at it too. As in Pectin (github.com/Cosmo/pectin, 0235b232) by Cosmo; MIT license. */
        if (opengl()) kpi_IORegistryEntry_setPropStr(service, kOpenGLRenderer, "AppleMetalOpenGLRenderer");
    }
    kpi_IORegistryEntry_setPropU64(service, "IOAccelRevision", 2u, 32u);
    kpi_IORegistryEntry_setPropU64(service, "IOAcceleratorTypes", 1u, 32u);
    kpi_IORegistryEntry_setPropU64(service, "GPUCoreCount", cores, 32u);
    kpi_IORegistryEntry_setPropU64(service, "gpu-core-count", cores, 32u);

    IOService *parent = publish_under(node, resources) ? node : resources;
    return publish_under(service, parent) ? service : nullptr;
}

} // namespace

void accelerator_interrupt(bool always) noexcept {
    Accelerator *a = __atomic_load_n(&g, __ATOMIC_ACQUIRE);
    if (!a) return;
    /* the vertex half of a job alone gives the worker nothing to do */
    if (__atomic_exchange_n(&a->ended, false, __ATOMIC_ACQ_REL) || always) a->wake.signal();
}

void accelerator_account(uint64_t entered) noexcept {
    Accelerator *a = __atomic_load_n(&g, __ATOMIC_ACQUIRE);
    if (!a) return;
    if (a->service.ended()) __atomic_store_n(&a->ended, true, __ATOMIC_RELEASE);
    auto &l = a->load;
    const u64 now = now_usec(), us = now - l.seen;
    if (l.seen) {
        if (l.vertex || l.fragment) l.any_us += us, l.total_us += us;
        if (l.vertex) l.vertex_us += us;
        if (l.fragment) l.fragment_us += us;
        l.held_us += now - entered;
        if (now - entered > l.longest_us) l.longest_us = now - entered;
    }
    l.seen = now;
    l.vertex = a->hardware.gpu->active(g77::Vertex);
    l.fragment = a->hardware.gpu->active(g77::Fragment);
}

/* Was a job taken for done while it still ran (g77_jm.hpp, Ends)? All since the start. */
static void report_ends() noexcept {
    g77::Gpu::Ends ends[g77::Slots];
    g77::Gpu::Early e;
    g->memory.lock_gpu();
    for (u32 i = 0; i < g77::Slots; i++)
        ends[i] = g->hardware.gpu->ends(static_cast<g77::Slot>(i));
    e = g->hardware.gpu->last_early();
    g->memory.unlock_gpu();
    load_log::Text t;
    const auto add = [&t](const char *what, u64 value) {
        t.word(what);
        t.number(value);
    };
    for (u32 i = 0; i < g77::Slots; i++) {
        const auto &n = ends[i];
        add(i == g77::Vertex ? "; vertex, two at once " : "job ends: pixels, two at once ", n.both);
        add(", early ", n.early);
        add(", kept ", n.kept);
        add(", lost ", n.lost);
        add(", none ", n.empty);
        add(", us to none ", n.longest_us);
    }
    klog("[MT6893-GPU] %s\n", t.get());
    load_log::keep(t.get());
    if (const u32 order = g->hardware.gpu->order(); order & (g77::FlushAll | g77::Alone)) {
        const auto f = g->hardware.gpu->flushes();
        klog("[MT6893-GPU] order %u: all flushed before %u jobs, given up %u, longest %llu us\n", order,
             f.done, f.given_up, f.longest_us);
    }
    if (const u32 order = g->hardware.gpu->order(); order & g77::PriorityInTurns) {
        klog("[MT6893-GPU] TEST: the numbers above are with priority %u, now it is %u\n",
             order & g77::NoPriority ? 0u : 8u, order & g77::NoPriority ? 8u : 0u);
        g->memory.lock_gpu();
        g->hardware.gpu->set_order(order ^ g77::NoPriority);
        g->memory.unlock_gpu();
    }
    const u32 early = ends[g77::Vertex].early + ends[g77::Fragment].early;
    if (early == g->early_told || g->early_lines >= 8u) return;
    g->early_told = early;
    ++g->early_lines;
    klog("[MT6893-GPU] EARLY END %u: slot %u job %u, %u kHz for %llu us, chains %#x then %#x; status, head, "
         "config, next after the clear: "
         "%#x %#x %#x %#x; 1 us: %#x %#x %#x %#x; 3 us: %#x %#x %#x %#x\n",
         early, e.slot, e.number, e.clock_khz, e.clock_us, e.first_chain, e.chain, e.at[0].status,
         e.at[0].head, e.at[0].config, e.at[0].next, e.at[1].status, e.at[1].head, e.at[1].config,
         e.at[1].next, e.at[2].status, e.at[2].head, e.at[2].config, e.at[2].next);
}

/* What the CPU's caches cost: for the calls that queue a job, and for all jobs of this time. */
static void report_cleaning() noexcept {
    const auto now = g->service.cleaned();
    const auto &then = g->cleaned_told;
    const u64 calls = g->queued.calls ? g->queued.calls : 1u;
    load_log::Text t;
    const auto add = [&t](const char *what, u64 value) {
        t.word(what);
        t.number(value);
    };
    add("caches: calls that queue a job ", g->queued.calls);
    add(", ns for each ", g->queued.us * 1000u / calls);
    add(", of that cleaning ", g->queued.cleaning_us * 1000u / calls);
    add(", waiting for the lock ", g->queued.wait_us * 1000u / calls);
    add("; jobs ", now.jobs - then.jobs);
    add(", KiB cleaned before them ", (now.before - then.before) >> 10);
    add(", after ", (now.after - then.after) >> 10);
    add(", spared ", (now.spared - then.spared) >> 10);
    add(", ms cleaning in all ", (g->memory.cleaning_us - g->cleaning_told) / 1000u);
    klog("[MT6893-GPU] %s\n", t.get());
    load_log::keep(t.get());
    g->cleaned_told = now;
    g->cleaning_told = g->memory.cleaning_us;
    g->queued = {};
}

void report_load(uint64_t us, uint64_t pictures) noexcept {
    if (!__atomic_load_n(&g, __ATOMIC_ACQUIRE) || !us) return;
    const Locked l;
    g->memory.lock_gpu();
    accelerator_account(now_usec());
    const auto load = g->load;
    g->load.any_us = g->load.vertex_us = g->load.fragment_us = g->load.held_us = g->load.longest_us = 0;
    g->memory.unlock_gpu();
    const u64 jobs = g->service.status(0).completed - g->jobs_told;
    g->jobs_told += jobs;
    load_log::Text t;
    const auto add = [&t](const char *what, u64 value) {
        t.word(what);
        t.number(value);
    };
    add("GPU busy ", load.any_us * 100u / us);
    add("%, pictures ", pictures);
    add(" in ", us / 1000000u);
    add(" s, jobs ", jobs);
    add(", failed so far ", g->service.failed());
    add(", ms vertex and compute ", load.vertex_us / 1000u);
    add(", pixels ", load.fragment_us / 1000u);
    add(", us for each picture ", pictures ? load.any_us / pictures : 0u);
    add(", lock held ", load.held_us);
    add(", longest ", load.longest_us);
    klog("[MT6893-GPU] %s\n", t.get());
    load_log::keep(t.get());
    report_cleaning();
    report_ends();
    if (const auto o = g->service.order(); o.pictures) { /* since the start; the first two must stay 0 */
        load_log::Text line;
        line.word("order: pictures ");
        line.number(o.pictures);
        line.word(", drawing jobs still running when the panel's job ended ");
        line.number(o.early);
        line.word(", jobs that drew into a picture while the display had it ");
        line.number(o.late);
        line.word("; into the last one again after that ");
        line.number(o.again); /* harmless: the panel has its own copy by then */
        klog("[MT6893-GPU] %s\n", line.get());
        load_log::keep(line.get());
    }
    for (uint32_t i = g->failure_count > 3u ? g->failure_count - 3u : 0u; i < g->failure_count; i++) {
        const auto &f = g->failures[i % 3u];
        load_log::Text line;
        const auto put = [&line](const char *what, u64 value, bool hex) {
            line.word(what);
            if (!hex) return line.number(value);
            char digits[17] = {}; /* a 64-bit number, without zeros in front */
            u32 n = 1;
            while (n < 16u && value >> (4u * n))
                n++;
            for (u32 k = 0; k < n; k++)
                digits[k] = "0123456789abcdef"[value >> (4u * (n - 1u - k)) & 15u];
            line.word(digits);
        };
        put("job ", f.what.number, false);
        put(" FAILED at ", f.seconds, false);
        line.word(" s: ");
        line.word(malum_fail_name(f.what.reason));
        put(", status 0x", f.what.status, true);
        put(", address 0x", f.what.has_address ? f.what.address : 0u, true);
        line.word(" ");
        line.word(malum_access_name(f.what.access));
        line.word(", of ");
        line.word(f.name);
        put("; buffer before it 0x", f.what.near_va, true);
        put(", bytes ", f.what.near_bytes, false);
        char kind[9];
        line.word(", ");
        line.word(malum_buffer_kind_name(f.what.near_kind, kind));
        if (f.what.near_named) line.word(", of this job");
        put("; gone 0x", f.what.gone_va, true);
        put(", jobs before ", f.what.gone_jobs, false);
        load_log::keep(line.get());
    }
    const u64 failed = g->service.failed();
    load_log::count_gpu(load.any_us, jobs, failed - g->failed_told);
    g->failed_told = failed;
}

bool drain_accelerator(uint32_t wait_ms) noexcept {
    if (!__atomic_load_n(&g, __ATOMIC_ACQUIRE)) return true;
    const uint64_t start = now_usec();
    for (;;) {
        {
            const Locked l;
            g->stopping = true;
            if (!g->service.busy()) return true;
        }
        if (now_usec() - start >= wait_ms * uint64_t{1000}) return false;
        kpi_IOSleep(1);
    }
}

bool start_accelerator(const ClientHardware &hardware, g77::Events *&events) noexcept {
    void *memory = kpi_IOMallocData(sizeof(Accelerator));
    if (!memory) return false;
    auto *a = new (memory) Accelerator(hardware);
    if (!a->memory.tables.alloc(kTablePages * 4096) || !(a->lock = kpi_IOLockAlloc()) || !a->wake.enable()) {
        klog("[MT6893-GPU] accelerator: no memory\n");
        return false;
    }
    a->memory.lock_gpu();
    events = &a->service;
    a->memory.unlock_gpu();
    if (!a->service.start()) {
        klog("[MT6893-GPU] accelerator: the MMU does not answer\n");
        return false;
    }
    __atomic_store_n(&g, a, __ATOMIC_RELEASE);
    if (!kpi_IOCreateThread(worker, nullptr) || !g_live.install(publish)) {
        klog("[MT6893-GPU] accelerator: IOKit refuses it\n");
        return false;
    }
    return true;
}

/* ---- for the clock ---- */

uint64_t busy_us(bool &working) noexcept {
    g->memory.lock_gpu();
    accelerator_account(now_usec());
    const u64 us = g->load.total_us;
    working = g->load.vertex || g->load.fragment;
    g->memory.unlock_gpu();
    return us;
}
#ifndef MALUM_WIFI /* the tests, see mt6893_gpu_clock.cpp */
bool test_buffer(uint64_t bytes, TestBuffer &out, bool desktop) noexcept {
    const Locked l;
    out.owner = desktop ? kTurnOwner : kTester;
    static bool told = false;
    if (desktop && !told) g->service.desktop(kTurnOwner), told = true; /* there is no display in a test */
    if (g->service.create(bytes, out.owner, out.handle, out.va) != g77::Result::Ok) return false;
    g77::Pages *pages = g->service.pages(out.handle, out.owner);
    pages->cpu_mapped = true;
    out.at = static_cast<Block *>(pages->object)->at;
    return true;
}
void test_sync(const TestBuffer &buffer) noexcept {
    const Locked l;
    (void)g->service.sync(buffer.handle, buffer.owner, 0u, 0u);
}
volatile uint32_t *test_uncached(const TestBuffer &buffer) noexcept {
    const Locked l;
    u64 bytes = 0;
    const u64 pa = g->memory.segment(*g->service.pages(buffer.handle, buffer.owner), 0u, &bytes);
    klog("[GPU-JOB] buffer %#x: memory %#llx, CPU attribute %#x\n", buffer.va, pa,
         memory_attribute(buffer.at));
    return pa && bytes >= 0x4000u ? reinterpret_cast<volatile uint32_t *>(kpi_ml_io_map(pa, 0x4000u))
                                  : nullptr;
}
/* No cache maintenance here: test_sync() before, and after the end for what the GPU wrote. */
uint64_t test_submit(const TestBuffer &job, const TestBuffer *use, uint32_t count) noexcept {
    MalumQueuedCsd q{};
    q.csd.cfg[0] = job.va;
    q.bo_handles[q.bo_count++] = job.handle;
    for (uint32_t i = 0; i < count; ++i)
        q.bo_handles[q.bo_count++] = use[i].handle;
    u64 number = 0;
    for (uint32_t tries = 0; tries < 2000; ++tries) {
        g77::Result r = g77::Result::Offline;
        {
            const Locked l;
            if (!g->stopping) r = g->service.submit(q, job.owner, number);
        }
        if (r == g77::Result::Ok) {
            g->wake.signal();
            return number;
        }
        if (r != g77::Result::Busy) return 0;
        kpi_IOSleep(1);
    }
    return 0;
}
bool test_wait(uint64_t number) noexcept {
    const Locked l;
    g77::Service::Status status{};
    return number && wait(number, kLongestWaitUs, status) == kIOReturnSuccess;
}
#endif
void give_up_gpu() noexcept {
    {
        const Locked l;
        g->clock_lost = true;
    }
    g->wake.signal();
}
#ifndef MALUM_WIFI /* the tests, see mt6893_gpu_clock.cpp */
bool test_healthy() noexcept {
    const Locked l;
    return !g->given_up && !g->service.failed() && !g->resets_told;
}
bool test_alive() noexcept {
    const Locked l;
    return !g->given_up && !g->resets_told;
}
void test_report(uint64_t number) noexcept {
    const Locked l;
    g77::Service::Failure f{};
    const bool failed = g->service.failure(number, f);
    g->memory.lock_gpu();
    const u32 as = g->hardware.gpu->look(0).slot[g77::Vertex].config & 15u;
    const auto look = g->hardware.gpu->look(as);
    g->memory.unlock_gpu();
    const auto &s = look.slot[g77::Vertex];
    klog("[MT6893-GPU] job %llu: %s, status %#x, address %#llx; slot status %#x head %#x config %#x next "
         "%#x; space %u config %#x status %#x "
         "fault %#x at %#llx; MMU raw %#x, GPU raw %#x\n",
         number, failed ? "failed" : "no failure noted", f.status, f.address, s.status, s.head, s.config,
         s.command_next, as, look.config, look.as_status, look.fault_status, look.fault_address, look.mmu_raw,
         look.gpu_raw);
}
#endif

/* ---- turning pictures onto the panel ---- */

namespace {
/* An owner like any client of the desktop, so with an address space of its own: the shader, the panel, and the few surfaces that
 * WindowServer takes turns with. They stay mapped from one picture to the next. No cache maintenance: the CPU sees these surfaces
 * uncached (mt6893_iomfb.cpp), and the GPU cleans its own caches at the end of a job. */
struct Turner {
    static constexpr u64 kOwner = kTurnOwner; /* no address of a client */
    static constexpr uint32_t kKept = 4;
    static constexpr u64 kIdleUs = 5000000, kPatienceUs = 3000000; /* longer than a job may take */
    enum { Unknown, Off, Fresh, Ready, Broken } state = Unknown;
    u32 job = 0, job_va = 0, panel = 0, panel_va = 0;
    uint8_t *memory = nullptr;
    struct Kept {
        IOSurface *surface;
        u32 handle, va;
        u64 bytes, used;
    } kept[kKept] = {};
};
Turner g_turner;

/* Memory of somebody else for the GPU only. `surface` or null: who owns `memory`; one reference is taken over. */
bool turn_adopt(IOMemoryDescriptor *memory, IOSurface *surface, u32 &handle, u32 &va, u64 &bytes) noexcept {
    auto *block = memory ? static_cast<Block *>(kpi_IOMallocData(sizeof(Block))) : nullptr;
    if (!block || kpi_IOGeneralMemoryDescriptor_prepare(memory, kIODirectionInOut) != kIOReturnSuccess) {
        if (block) kpi_IOFreeData(block, sizeof(Block));
        if (surface || memory)
            kpi_OSObject_release(surface ? reinterpret_cast<const OSObject *>(surface)
                                         : reinterpret_cast<const OSObject *>(memory));
        return false;
    }
    *block = {memory, nullptr, surface, nullptr};
    bytes = kpi_IOMemoryDescriptor_getLength(memory) & ~u64{4095};
    const g77::Pages pages{block, bytes, false, surface};
    const g77::Result r = g->service.adopt(pages, Turner::kOwner, handle, va);
    if (r != g77::Result::Ok && r != g77::Result::Offline) g->memory.release(pages);
    return r == g77::Result::Ok;
}

bool turn_prepare(const TurnRequest &r) noexcept {
    Turner &t = g_turner;
    if (t.state != Turner::Fresh) return t.state == Turner::Ready;
    t.state = Turner::Broken;
    g->service.desktop(Turner::kOwner);
    u64 bytes = 0;
    if (g->service.create(mt6893_turn::kBytes, Turner::kOwner, t.job, t.job_va) != g77::Result::Ok ||
        !turn_adopt(kpi_IOMemoryDescriptor_withPhysicalAddress(r.panel, r.panel_bytes, kIODirectionInOut),
                    nullptr, t.panel, t.panel_va, bytes) ||
        bytes != r.panel_bytes) {
        klog("[MT6893-GPU] no memory to turn pictures: the CPU does it\n");
        return false;
    }
    t.memory = static_cast<Block *>(g->service.pages(t.job, Turner::kOwner)->object)->at;
    mt6893_turn::write_programs(t.memory, t.job_va);
    cpu_cache_clean_inv(t.memory, mt6893_turn::kBytes);
    t.state = Turner::Ready;
    klog("[MT6893-GPU] turns the pictures onto the panel\n");
    return true;
}

Turner::Kept *turn_surface(IOSurface *surface) noexcept {
    Turner::Kept *place = nullptr;
    for (auto &k : g_turner.kept) {
        if (k.surface == surface) return &k;
        if (!place || (place->surface && (!k.surface || k.used < place->used))) place = &k;
    }
    if (place->surface) (void)g->service.destroy(place->handle, Turner::kOwner);
    *place = {};
    kpi_OSObject_retain(reinterpret_cast<const OSObject *>(surface));
    Turner::Kept k{surface, 0, 0, 0, 0};
    if (!turn_adopt(kpi_IOSurface_getMemoryDescriptor(surface), surface, k.handle, k.va, k.bytes))
        return nullptr;
    *place = k;
    return place;
}
} // namespace

bool can_turn() noexcept {
    const Accelerator *a = __atomic_load_n(&g, __ATOMIC_ACQUIRE);
    if (!a || a->given_up || a->stopping || a->hardware.tests_only) return false;
    Turner &t = g_turner;
    if (t.state == Turner::Unknown) {
        uint32_t wanted = 1;
        if (!kpi_PE_parse_boot_argn("malum_display_gpu", &wanted, sizeof(wanted))) wanted = 1;
        t.state = wanted ? Turner::Fresh : Turner::Off;
    }
    return t.state == Turner::Fresh || t.state == Turner::Ready;
}

uint64_t hand_over(const void *surface) noexcept {
    if (!surface || !__atomic_load_n(&g, __ATOMIC_ACQUIRE)) return 0u;
    const Locked l;
    return g->service.hand_over(surface);
}
void let_go(uint64_t number) noexcept {
    if (!number) return;
    const Locked l;
    g->service.let_go(number);
}

bool turn(const TurnRequest &r, uint64_t &handed_over) noexcept {
    if (!can_turn()) return false;
    Turner &t = g_turner;
    const Locked l;
    if (!turn_prepare(r)) return false;
    Turner::Kept *k = turn_surface(r.surface);
    constexpr uint32_t kRows = 750, kColumns = 1334;
    if (!k || r.offset + u64{r.pitch} * (kRows - 1) + kColumns * (r.half ? 8u : 4u) > k->bytes ||
        r.panel_offset + u64{r.panel_pitch} * (kColumns - 1) + kRows * 4u > r.panel_bytes)
        return false;
    kpi_clock_get_uptime(&k->used);
    mt6893_turn::write_job(t.memory, t.job_va,
                           {static_cast<u32>(k->va + r.offset), r.pitch,
                            static_cast<u32>(t.panel_va + r.panel_offset), r.panel_pitch, r.half});
    cpu_cache_clean_inv(t.memory, mt6893_turn::kProgramsAt);
    MalumQueuedCsd q{};
    q.csd.cfg[0] = t.job_va + mt6893_turn::kJobAt;
    q.bo_count = 3;
    q.bo_handles[0] = t.job;
    q.bo_handles[1] = t.panel;
    q.bo_handles[2] = k->handle;
    u64 number = 0;
    g77::Result result;
    for (uint32_t tries = 0; (result = g->stopping ? g77::Result::Offline
                                                   : g->service.submit(q, Turner::kOwner, number,
                                                                       k->handle)) == g77::Result::Busy &&
                             tries < 100;
         ++tries) { /* WindowServer has filled the queue */
        uint64_t now = 0, delta = 0;
        kpi_clock_get_uptime(&now);
        kpi_nanoseconds_to_absolutetime(5000000u, &delta);
        (void)kpi_IOLockSleepDeadline(g->lock, g, now + delta, kThreadUnint);
    }
    if (result != g77::Result::Ok) return false;
    g->wake.signal();
    clock_wake();
    handed_over = now_usec();
    g77::Service::Status status{};
    if (wait(number, Turner::kPatienceUs, status) == kIOReturnSuccess) return true;
    /* Its memory may still be in use: never write into it again. */
    if (!status.done) t.state = Turner::Broken;
    return false;
}

void turn_idle() noexcept {
    if (!__atomic_load_n(&g, __ATOMIC_ACQUIRE) || g_turner.state != Turner::Ready) return;
    uint64_t now = 0, delta = 0, newest = 0;
    kpi_clock_get_uptime(&now);
    kpi_nanoseconds_to_absolutetime(Turner::kIdleUs * 1000u, &delta);
    const Locked l;
    for (const auto &k : g_turner.kept)
        if (k.used > newest) newest = k.used;
    for (auto &k : g_turner.kept)
        if (k.surface && k.used != newest && now - k.used > delta) {
            (void)g->service.destroy(k.handle, Turner::kOwner);
            k = {};
        }
}

/* Before the CPU gets a surface with the options of IOSurfaceLock: as Apple's drivers have it (measured on a Mac), one
 * that reads waits for the jobs that write there, one that writes also for those that read. One that does not want
 * to wait (AvoidSync) is refused while a job writes. The plug-in marks its own locks, with which the CPU touches no
 * pixel: they pass. Jobs count only if their program has said that it relies on this (relies_on_lock), so with an
 * older plug-in every lock is as it was. False: refused.
 *
 * Every wait ends: a job that fails or hangs is ended by the worker, which wakes all who wait, and so does a GPU that is
 * given up; and there is a limit. The sleep gives g->lock up, and the callers of lockSurface hold no other lock here. */
constexpr uint32_t kLockReads = 1u, kLockAvoidSync = 2u;
bool surface_lock(IOSurface *surface, uint32_t options) noexcept {
    if (options & MALUM_LOCK_NO_PIXELS || !__atomic_load_n(&g, __ATOMIC_ACQUIRE) || !lock_waits()) return true;
    const Locked l;
    const u64 writer = g->service.writer(surface);
    g77::Service::Status status = g->service.status(writer);
    if (options & kLockAvoidSync && writer && !status.done) return false;
    const u64 number = options & kLockReads ? writer : g->service.user(surface);
    if (number && wait(number, kLongestWaitUs, status) != kIOReturnSuccess && !status.done) {
        static uint32_t told;
        if (told++ < 8u)
            klog("[MT6893-GPU] a surface's lock did not get job %llu's end, %llu have ended\n", number,
                 status.completed);
    }
    if (writer) g->service.to_cpu(surface);
    return true;
}

} // namespace malum::mt6893_gpu

/* IOSurface::lockSurface(options, seed) begins here. A program that passes a picture on once its command buffer is
 * scheduled, not completed, may count on it that a lock waits for the GPU. malum_lock_waits=0: as without this. */
extern "C" __attribute__((used, visibility("hidden"))) bool malum_mt6893_surface_lock(malum::IOSurface *surface,
                                                                                      uint32_t options) {
    return malum::mt6893_gpu::surface_lock(surface, options);
}
static_assert(MALUM_LOCK_NO_PIXELS == 1u << 30);
extern "C" __attribute__((naked, used, section(".text.malum_hooks"))) void malum_mt6893_surface_lock_hook() {
    __asm__("sub  sp, sp, #48\n"
            "stp  x29, x30, [sp, #32]\n"
            "add  x29, sp, #32\n"
            "stp  x0, x1, [sp]\n"
            "str  x2, [sp, #16]\n"
            "bl   malum_mt6893_surface_lock\n"
            "mov  w9, w0\n"
            "ldr  x2, [sp, #16]\n"
            "ldp  x0, x1, [sp]\n"
            "ldp  x29, x30, [sp, #32]\n"
            "add  sp, sp, #48\n"
            "tbz  w9, #0, 1f\n"
            "and  w1, w1, #0xbfffffff\n" /* without MALUM_LOCK_NO_PIXELS */
            "b    kpi_IOSurface_lockSurface + 4\n"
            "1: mov w0, #0x2cc\n" /* kIOReturnCannotLock */
            "movk w0, #0xe000, lsl #16\n"
            "ret\n");
}
