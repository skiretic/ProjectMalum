// SPDX-License-Identifier: MIT
/* UFS driver of the MT6893 kext: the IOBlockStorageDevice service, DMA and interrupts around ufs_core.hpp.
 *
 * The internal storage holds the machine's firmware, calibration data and another system. What macOS gets to see
 * (ufs_window.hpp):
 *   - nothing given: the whole data unit, READ ONLY, for diagnosis;
 *   - malum_ufs_read=GUID: only the disk nested in that partition, READ ONLY;
 *   - malum_ufs_write=GUID: the same disk, writable. ufs_guard.hpp checks each request right before the doorbell;
 *   - in the build for the device's userdata, that partition only, at its known place (ufs_userdata.hpp);
 *   - no disk at all if such an argument is given but anything about it or the unit's GPT is wrong.
 * The device has a write cache: a finished write is safe only after doSynchronizeCache(), as macOS expects.
 *
 * Boot-args: malum_ufs=1 turns the driver on. malum_ufs_irq=0 polls. malum_ufs_check=LBA:COUNT,... (blocks of the unit)
 * reads these ranges and prints their CRC-32. malum_ufs_bench=MIB measures reads. malum_ufs_write_test=N writes a pattern
 * into a partition named MALUM-SCRATCH and shows macOS no disk. malum_ufs_cold=1 lets the driver start the MT6893's link
 * itself (mt6893_flashlink.hpp), when Linux left none, after a fatal error, and always after the first bootloader, whose link is in
 * an unknown state; malum_ufs_gear=N limits its gear, 0 is slow.
 * Not in the read-only build. malum_ufs_log=1 prints every line again with a checksum (ufs_journal.hpp).
 *
 * For a test of the recovery, malum_ufs_fault=SECONDS: that long after the start one reset on purpose, while requests are open.
 *
 * g->lock guards the core and the requests' states. Callers submit and return; one thread, the collector, is woken by the
 * interrupt, takes what is finished and calls the completions without the lock. A completion may start the next request
 * right there, so a collector that finds no free slot collects instead of sleeping. The handler only turns the interrupt
 * off.
 *
 * The disk service (the subclass of IOBlockStorageDevice and its registration) is after mt6893_msdc.cpp, and with it
 * after Malum's drivers/bcm2712/sdhci_bcm2712.cpp (cam396, MIT) and the ROCK 5B port's rk3588_dwmmc.cpp (pull request
 * 57 of Project Malum) by Sven Guenther (0x6e3078, MIT). */

#include <stddef.h>
#include <stdint.h>

#include "irq_kernel.hpp"
#include "malum_platform.hpp"
#include "mt6893_disk_use.hpp"
#include "mt6893_safety.hpp"
#include "mt6893_msdc_proto.hpp"
#include "mt6893_ufs_kernel.hpp"
#include "mt6893_usb_proto.hpp"
#include "request_memory.hpp"
#include "storage_props.hpp"
#include "ufs_journal.hpp"
#include "ufs_window.hpp"
#include "vma2_kpi.hpp"

extern "C" uintptr_t kpi_ml_static_ptovirt(uint64_t paddr);

namespace malum::mt6893_ufs {
namespace {

using namespace malum::ufs;
using mt6893_msdc::DiskArg;

constexpr const char *kClassName = "MalumMt6893UFS";
constexpr const char *kNode = "/arm-io/mt6893-ufs";
constexpr uint32_t kInstanceSize = 0x200u;
constexpr uint32_t kLine = 64u; /* cache line of the A55 and the A78 */
constexpr uint32_t kBounces = 2u;
constexpr uint32_t kMaxBlocks = kMaxRequestBytes / kBlockBytes;
constexpr uint32_t kNapUs = 10000u, kPollNapUs = 100u, kIdleNapUs = 1000000u, kMaxMissed = 3u;
constexpr uint32_t kStorageForceUnitAccess = 1u; /* kIOStorageOptionForceUnitAccess */

struct Extent {
    uint64_t phys;
    uint32_t bytes;
};
/* A completion to call. Made when the request comes in, so that finishing one cannot fail for lack of memory. */
struct Note {
    Note *next;
    IOStorageCompletion completion;
    uint64_t bytes;
    bool ok;
};
struct Request {
    IOMemoryDescriptor *buffer; /* null: a flush, or this driver's own read or write */
    Note *note;                 /* null: somebody waits for `finished` */
    uint64_t bytes;
    uint64_t came_us; /* when the system asked for it; 0: nobody counts it */
    int bounce;       /* -1: the device reads and writes the buffer itself */
    uint32_t extents;
    bool write;
    bool finished;
    bool ok;
};

struct Driver {
    Controller<KernelHost> core;
    IOLock *lock;
    IOService *svc;
    platform::UncachedDmaRegion lists, descriptors;
    platform::DeviceDmaRegion bounce[kBounces];
    uint8_t *bounce_va[kBounces];
    bool bounce_used[kBounces];
    Request requests[kMaxSlots];
    Extent *extents;    /* kMaxSegments for each slot */
    void *collector;    /* the thread, or before it runs whoever waits */
    Note *first, *last; /* completions to call; only the collector's */
    Disk disk;
    char vendor[9], product[17], revision[5];
    uint32_t interrupt;
    bool interrupts, running, publish_deferred, all_bounce;
    bool woken;
    bool closing, stopped; /* quiesce() asked for the end, and the collector has reached it */
    uint32_t missed, refused_writes, bounced;
    uint64_t reads, writes, flushes, failures, bytes, max_depth, told, told_us;
    uint64_t fault_us; /* malum_ufs_fault: when, 0 for never */
    mt6893_msdc::DiskUse use;
};

Driver *g = nullptr; /* on the heap: the kext's static data has little room */
DeviceInterrupt g_irq{};
CustomMetaClass g_meta{};
uint64_t *g_vptr = nullptr;

Extent *extents_of(int slot) noexcept {
    return g->extents + static_cast<uint32_t>(slot) * kMaxSegments;
}

/* Write back and drop the cache lines of a buffer that consists of whole lines. */
void maintain(const Request &r, int slot) noexcept {
    if (r.bounce >= 0) {
        cpu_cache_clean_inv(g->bounce_va[r.bounce], r.bytes);
        return;
    }
    const Extent *e = extents_of(slot);
    for (uint32_t i = 0u; i < r.extents; ++i)
        for (uint32_t done = 0u; done < e[i].bytes;) {
            const uint64_t pa = e[i].phys + done;
            const auto to_page_end = static_cast<uint32_t>(kHostPageSize - (pa & (kHostPageSize - 1u)));
            const uint32_t left = e[i].bytes - done, n = left < to_page_end ? left : to_page_end;
            cpu_cache_clean_inv(reinterpret_cast<void *>(kpi_ml_static_ptovirt(pa)), n);
            done += n;
        }
}

/* The buffer's place in memory. False if the device may not use it: it does not see the caches, so a buffer that shares a
 * line with other data would take that data's changes with it, or lose them. */
bool find_extents(int slot, IOMemoryDescriptor *buffer, uint64_t total) noexcept {
    if (g->all_bounce || !request_memory::has_segments(buffer)) return false;
    Extent *e = extents_of(slot);
    uint32_t n = 0u;
    for (uint64_t done = 0u; done < total;) {
        IOByteCount len = 0u;
        const uint64_t pa = request_memory::segment(buffer, done, &len);
        if (pa == 0u || len == 0u) return false;
        if (len > total - done) len = total - done;
        if (len > kMaxSegmentBytes) len = kMaxSegmentBytes; /* the rest in the next round */
        if (((pa | len) & (kLine - 1u)) != 0u || !mt6893_usb::dma_in_ram(pa, len)) return false;
        done += len;
        if (n != 0u && e[n - 1u].phys + e[n - 1u].bytes == pa && e[n - 1u].bytes + len <= kMaxSegmentBytes) {
            e[n - 1u].bytes += static_cast<uint32_t>(len);
            continue;
        }
        if (n == kMaxSegments) return false;
        e[n++] = {pa, static_cast<uint32_t>(len)};
    }
    g->requests[slot].extents = n;
    return true;
}

void wake_waiters() noexcept {
    kpi_IOLockWakeup(g->lock, &g->requests, false);
}
void collect_or_nap() noexcept;
/* With the lock held; it is given up meanwhile. Look again afterwards. */
void wait_for_change() noexcept {
    if (kpi_current_thread() != g->collector) {
        (void)kpi_IOLockSleep(g->lock, &g->requests, kThreadUnint);
        return;
    }
    kpi_IOLockUnlock(g->lock);
    collect_or_nap();
    kpi_IOLockLock(g->lock);
}

/* -1 once the unit is gone. */
int take_slot() noexcept {
    platform::ScopedIoLock guard(g->lock);
    for (;;) {
        const bool closed = __atomic_load_n(&g->closing, __ATOMIC_ACQUIRE);
        if (g->core.dead || (closed && kpi_current_thread() != g->collector)) return -1;
        const int slot = g->core.acquire();
        if (slot >= 0) {
            g->requests[slot] = {};
            g->requests[slot].bounce = -1;
            return slot;
        }
        wait_for_change();
    }
}
int take_bounce() noexcept {
    platform::ScopedIoLock guard(g->lock);
    for (;;) {
        for (uint32_t i = 0u; i < kBounces; ++i)
            if (!g->bounce_used[i]) {
                g->bounce_used[i] = true;
                ++g->bounced;
                return static_cast<int>(i);
            }
        if (g->core.stuck) return -1; /* the other requests never end */
        wait_for_change();
    }
}
void give_back_locked(int slot) noexcept {
    if (g->requests[slot].bounce >= 0) g->bounce_used[g->requests[slot].bounce] = false;
    g->core.release(slot);
    wake_waiters();
}

bool add_segments(int slot) noexcept {
    const Request &r = g->requests[slot];
    if (r.bounce < 0) {
        const Extent *e = extents_of(slot);
        for (uint32_t i = 0u; i < r.extents; ++i)
            if (!g->core.add_segment(slot, e[i].phys, e[i].bytes)) return false;
        return true;
    }
    for (uint64_t done = 0u; done < r.bytes; done += kMaxSegmentBytes) {
        const uint64_t left = r.bytes - done;
        if (!g->core.add_segment(slot, g->bounce[r.bounce].phys + done,
                                 static_cast<uint32_t>(left < kMaxSegmentBytes ? left : kMaxSegmentBytes)))
            return false;
    }
    return true;
}

/* Hands a slot to the device; false gives it back. */
bool send(int slot, bool flush, bool fua, uint64_t lba) noexcept {
    const Request &r = g->requests[slot];
    bool ok = flush;
    if (!flush) {
        maintain(r, slot);
        ok = add_segments(slot);
    }
    platform::ScopedIoLock guard(g->lock);
    ok =
        ok && (flush ? g->core.submit_flush(slot)
                     : g->core.submit(slot, r.write, fua, lba, static_cast<uint32_t>(r.bytes / kBlockBytes)));
    if (!ok) {
        give_back_locked(slot);
        return false;
    }
    const uint32_t depth = g->core.pending();
    if (depth > g->max_depth) g->max_depth = depth;
    ++(flush ? g->flushes : r.write ? g->writes : g->reads);
    g->bytes += r.bytes;
    return true;
}

/* The device is done with a slot. Without the lock. */
void finish(int slot) noexcept {
    Request &r = g->requests[slot];
    bool ok = g->core.slots[slot].ok;
    const uint64_t now = now_usec();
    if (!r.write && r.bytes != 0u) maintain(r, slot); /* drop what the CPU fetched ahead meanwhile */
    if (ok && r.buffer && r.bounce >= 0 && !r.write)
        ok = kpi_IOMemoryDescriptor_writeBytes(r.buffer, 0u, g->bounce_va[r.bounce], r.bytes) == r.bytes;
    if (Note *note = r.note) {
        note->ok = ok;
        note->next = nullptr;
        (g->first ? g->last->next : g->first) = note;
        g->last = note;
    }
    platform::ScopedIoLock guard(g->lock);
    if (!ok) ++g->failures;
    if (r.came_us != 0u) {
        const uint64_t us = now - r.came_us;
        ++g->use.requests[r.write];
        g->use.bytes[r.write] += r.bytes;
        g->use.wait_us[r.write] += us;
        if (us > g->use.longest_us) g->use.longest_us = us;
    }
    if (r.note) {
        give_back_locked(slot);
    } else {
        r.ok = ok;
        r.finished = true; /* its owner gives the slot back */
        wake_waiters();
    }
}

/* One look at the controller. Returns the number of requests finished and how many are still open. */
uint32_t collect(uint32_t &pending) noexcept {
    uint32_t done = 0u;
    {
        platform::ScopedIoLock guard(g->lock);
        done = g->core.poll();
        for (uint32_t i = 0u; i < g->core.slot_count; ++i)
            if (g->requests[i].finished) done &= ~(1u << i);
        pending = g->core.pending();
        if (g->interrupts) g->core.arm();
        if (g->core.dead) wake_waiters();
    }
    uint32_t n = 0u;
    for (uint32_t i = 0u; i < g->core.slot_count; ++i)
        if ((done >> i & 1u) != 0u) {
            finish(static_cast<int>(i));
            ++n;
        }
    return n;
}

void print_counters(const char *when) noexcept {
    klog("[UFS] %s: %llu reads, %llu writes, %llu flushes, %llu MiB, %llu at once, %u bounced, %llu failed\n",
         when, g->reads, g->writes, g->flushes, g->bytes >> 20, g->max_depth, g->bounced, g->failures);
    klog("[UFS] %s: %u retries, %u resets, %u link errors, %u refused by the guard, %s\n", when,
         g->core.retries, g->core.resets, g->core.link_errors, g->core.refused,
         g->interrupts ? "interrupts" : "polling");
}

/* A finished request that no interrupt announced: after a few in a row the interrupt is taken for dead. */
void count_missed(bool woken) noexcept {
    if (woken) {
        g->missed = 0u;
    } else if (++g->missed == kMaxMissed) {
        platform::ScopedIoLock guard(g->lock);
        g->interrupts = false;
        g->core.quiet();
        klog("[UFS] the interrupt does not arrive: polling\n");
    }
}

/* Finish what is done; if nothing is, sleep until the interrupt or for a moment. */
void collect_or_nap() noexcept {
    const uint32_t ticket = g_irq.ticket();
    uint32_t pending = 0u;
    if (collect(pending) != 0u) {
        if (g->interrupts) count_missed(g->woken);
        g->woken = true; /* what the next look finds came while this one was busy */
        return;
    }
    if (!g->running) {
        udelay(5u);
        return;
    }
    g->woken = g_irq.sleep(ticket, pending == 0u ? kIdleNapUs : g->interrupts ? kNapUs : kPollNapUs);
}

bool flush() noexcept;
/* The end: once all requests are back, what the device still holds in its cache is stored, and the lists stop. */
void stop_if_asked() noexcept {
    if (!__atomic_load_n(&g->closing, __ATOMIC_ACQUIRE) || g->stopped) return;
    {
        platform::ScopedIoLock guard(g->lock);
        wake_waiters(); /* who waits for a slot gets none any more */
        if (g->core.slots_in_use() != 0u) return;
    }
    const bool flushed = !g->core.policy.window.open || flush();
    platform::ScopedIoLock guard(g->lock);
    if (g->core.shut_down() && flushed) __atomic_store_n(&g->stopped, true, __ATOMIC_RELEASE);
}

void collector_round() noexcept {
    while (Note *note = g->first) {
        g->first = note->next;
        Note n = *note;
        kpi_IOFreeData(note, sizeof(Note));
        complete_storage(&n.completion, n.ok ? kIOReturnSuccess : kIOReturnIOError, n.ok ? n.bytes : 0u);
    }
    stop_if_asked();
    const uint64_t requests = g->reads + g->writes + g->flushes, now = now_usec();
    if (g->fault_us != 0u && now >= g->fault_us) {
        g->fault_us = 0u;
        platform::ScopedIoLock guard(g->lock);
        g->core.provoke_reset = g->core.host.can_restart(); /* else it would be the end of the disk */
        klog("[UFS] test: %s\n", g->core.provoke_reset ? "the next requests meet a reset"
                                                       : "no reset, this link cannot be started again");
    }
    if (requests != g->told && now - g->told_us > 30000000u) {
        g->told = requests;
        g->told_us = now;
        print_counters("so far");
    }
    collect_or_nap();
}

void collector(void *) noexcept {
    g->collector = kpi_current_thread();
    g->running = true;
    for (;;)
        collector_round();
}

void handle_interrupt(OSObject *, void *, IOService *, int) noexcept {
    g->core.quiet();
    g_irq.signal();
}

/* Waits for a request without a completion and gives its slot back. */
bool wait_and_give_back(int slot) noexcept {
    Request &r = g->requests[slot];
    if (g->running && !g->interrupts) g_irq.signal();
    platform::ScopedIoLock guard(g->lock);
    while (!r.finished) {
        if (g->core.stuck) return false;
        wait_for_change();
    }
    const bool ok = r.ok;
    r.finished = false;
    give_back_locked(slot);
    return ok;
}
/* This driver's own transfer through bounce buffer 0, before the collector runs. */
bool own_transfer(bool write, uint64_t lba, uint32_t blocks) noexcept {
    const int slot = take_slot();
    if (slot < 0) return false;
    Request &r = g->requests[slot];
    r.bounce = 0;
    r.bytes = static_cast<uint64_t>(blocks) * kBlockBytes;
    r.write = write;
    return send(slot, false, false, lba) && wait_and_give_back(slot);
}
bool flush() noexcept {
    const int slot = take_slot();
    return slot >= 0 && send(slot, true, false, 0u) && wait_and_give_back(slot);
}

/* IOBlockStorageDevice vtable callbacks */
const OSMetaClass *mc_getMetaClass(const void *) noexcept {
    return g_meta.as_meta();
}
OSObject *mc_alloc(const OSMetaClass *) noexcept {
    return nullptr;
}
void dtor_noop(void *) noexcept {} /* the one instance lives as long as the kernel */

IOReturn blk_unsupported(void *) noexcept {
    return kIOReturnUnsupported;
}
IOReturn blk_doFormatMedia(void *, uint64_t) noexcept {
    return kIOReturnUnsupported;
}
IOReturn blk_unsupported_flag(void *, bool) noexcept {
    return kIOReturnUnsupported;
}
uint32_t blk_doGetFormatCapacities(const void *, uint64_t *capacities, uint32_t max_count) noexcept {
    if (capacities && max_count >= 1u) capacities[0] = g->disk.blocks * kBlockBytes;
    return 1u;
}
IOReturn blk_doSynchronizeCache(void *) noexcept {
    if (!g->core.policy.window.open) return kIOReturnSuccess; /* nothing was ever written */
    return flush() ? kIOReturnSuccess : kIOReturnIOError;
}
IOReturn blk_doSynchronize(void *self, uint64_t, uint64_t, uint32_t) noexcept {
    return blk_doSynchronizeCache(self);
}

char *blk_getVendorString(void *) noexcept {
    return g->vendor;
}
char *blk_getProductString(void *) noexcept {
    return g->product;
}
char *blk_getRevisionString(void *) noexcept {
    return g->revision;
}
char *blk_getAdditionalInfo(void *) noexcept {
    static char s[] = "Project Malum UFS";
    return s;
}

template <typename T> IOReturn report(T *out, T value) noexcept {
    if (!out) return kIOReturnBadArgument;
    *out = value;
    return kIOReturnSuccess;
}
IOReturn blk_reportBlockSize(void *, uint64_t *out) noexcept {
    return report<uint64_t>(out, kBlockBytes);
}
IOReturn blk_reportMaxValidBlock(void *, uint64_t *out) noexcept {
    return report<uint64_t>(out, g->disk.blocks - 1u);
}
IOReturn blk_report_false(void *, bool *out) noexcept {
    return report(out, false);
}
IOReturn blk_reportWriteProtection(void *, bool *out) noexcept {
    return report(out, !g->core.policy.window.open);
}
IOReturn blk_getWriteCacheState(void *, bool *out) noexcept {
    return report(out, g->core.policy.window.open);
}
IOReturn blk_reportMediaState(void *, bool *present, bool *changed) noexcept {
    if (present) *present = true;
    if (changed) *changed = false;
    return kIOReturnSuccess;
}
IOReturn blk_reportPollRequirements(void *, bool *required, bool *expensive) noexcept {
    if (required) *required = false;
    if (expensive) *expensive = false;
    return kIOReturnSuccess;
}

/* `block` and `count` are in blocks of the disk that macOS sees, `lba` in blocks of the unit. */
IOReturn blk_doAsyncReadWrite(void *, IOMemoryDescriptor *buffer, uint64_t block, uint64_t count,
                              IOStorageAttributes *attributes, IOStorageCompletion *completion) noexcept {
    if (!buffer || !completion || !completion->action) return kIOReturnBadArgument;
    const IODirection dir = kpi_IOMemoryDescriptor_getDirection(buffer) & kIODirectionInOut;
    const uint64_t total = kpi_IOMemoryDescriptor_getLength(buffer);
    uint64_t lba = 0u;
    if (!g->disk.to_unit(block, count, total, lba) || (dir != kIODirectionIn && dir != kIODirectionOut))
        return kIOReturnBadArgument;
    const bool write = dir == kIODirectionOut;
    if (write && !g->core.policy.may_write(lba, count)) {
        const uint32_t n = __atomic_add_fetch(&g->refused_writes, 1u, __ATOMIC_RELAXED);
        if (n <= 16u || (n & (n - 1u)) == 0u) /* then only at powers of 2 */
            klog("[UFS] refused write %u: %llu blocks at %llu may not be written\n", n, count, lba);
        return kIOReturnNotWritable; /* EROFS */
    }
    if (count > kMaxBlocks) { /* IOKit splits what is larger than the limits below */
        klog("[UFS] BUG: a request of %llu blocks\n", count);
        return kIOReturnBadArgument;
    }

    const uint64_t came = now_usec();
    auto *note = static_cast<Note *>(kpi_IOMallocData(sizeof(Note)));
    if (!note) return kIOReturnNoMemory;
    *note = {nullptr, *completion, total, false};
    const int slot = take_slot();
    if (slot < 0) {
        kpi_IOFreeData(note, sizeof(Note));
        return kIOReturnIOError;
    }
    Request &r = g->requests[slot];
    r.buffer = buffer;
    r.note = note;
    r.bytes = total;
    r.came_us = came;
    r.write = write;
    bool ok = true;
    if (!find_extents(slot, buffer, total)) {
        r.bounce = take_bounce();
        ok = r.bounce >= 0 &&
             (!write || kpi_IOMemoryDescriptor_readBytes(buffer, 0u, g->bounce_va[r.bounce], total) == total);
        if (!ok) {
            platform::ScopedIoLock guard(g->lock);
            give_back_locked(slot);
        }
    }
    const bool fua = attributes && (attributes->options & kStorageForceUnitAccess) != 0u;
    if (!ok || !send(slot, false, fua, lba)) {
        kpi_IOFreeData(note, sizeof(Note));
        return kIOReturnIOError;
    }
    if (!g->interrupts) g_irq.signal(); /* the thread may be in a long sleep */
    return kIOReturnSuccess;
}

bool boot_flag(const char *name, bool fallback) noexcept {
    int value = 0;
    return kpi_PE_parse_boot_argn(name, &value, sizeof(value)) ? value != 0 : fallback;
}

void check_ranges() noexcept {
    const char *list = mt6893_msdc::check_list(kpi_PE_boot_args(), "malum_ufs_check=");
    uint64_t lba = 0u, count = 0u;
    while (mt6893_msdc::next_check(list, g->core.policy.blocks, lba, count)) {
        uint64_t us = 0u, done = 0u;
        uint32_t crc = 0u;
        while (done < count) {
            const uint64_t left = count - done;
            const uint32_t blocks = left < kMaxBlocks ? static_cast<uint32_t>(left) : kMaxBlocks;
            const uint64_t start = now_usec();
            if (!own_transfer(false, lba + done, blocks)) break;
            us += now_usec() - start;
            crc = mt6893_msdc::crc32(crc, g->bounce_va[0], static_cast<size_t>(blocks) * kBlockBytes);
            done += blocks;
        }
        klog("[UFS] check %llu:%llu %s, CRC-32 %#010x, %llu us, %llu MB/s\n", lba, count,
             done == count ? "read" : "FAILED", crc, us, us ? done * kBlockBytes / us : 0u);
    }
}

/* Reads `total` blocks from the start of the unit, `blocks` at a time, scattered if they are small, `depth` at once. All
 * into bounce buffer 0, so only the speed counts. */
void bench_reads(uint64_t total, uint32_t blocks, uint32_t depth) noexcept {
    uint64_t sent = 0u, finished = 0u, seed = 1u;
    uint32_t open = 0u;
    bool ok = true;
    const uint64_t start = now_usec();
    while ((ok && sent < total) || open != 0u) {
        while (ok && sent < total && open < depth) {
            const int slot = g->core.acquire();
            if (slot < 0) {
                ok = open != 0u; /* none to wait for: the driver has given up */
                break;
            }
            seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
            const uint64_t lba = blocks >= 32u ? sent : (seed >> 33) % (g->core.policy.blocks - blocks);
            const uint64_t bytes = static_cast<uint64_t>(blocks) * kBlockBytes;
            for (uint64_t at = 0u; at < bytes; at += kMaxSegmentBytes)
                ok = ok && g->core.add_segment(
                               slot, g->bounce[0].phys + at,
                               static_cast<uint32_t>(bytes < kMaxSegmentBytes ? bytes : kMaxSegmentBytes));
            ok = ok && g->core.submit(slot, false, false, lba, blocks);
            if (!ok) {
                g->core.release(slot);
                break;
            }
            sent += blocks;
            ++open;
        }
        const uint32_t done = g->core.poll();
        for (uint32_t i = 0u; i < g->core.slot_count; ++i)
            if ((done >> i & 1u) != 0u) {
                ok = ok && g->core.slots[i].ok;
                g->core.release(static_cast<int>(i));
                finished += blocks;
                --open;
            }
        if (g->core.stuck) return;
    }
    const uint64_t us = now_usec() - start;
    klog("[UFS] bench: %u KiB x %u: %s, %llu MB/s, %llu requests/s\n", blocks * (kBlockBytes / 1024u), depth,
         ok ? "ok" : "FAILED", us ? finished * kBlockBytes / us : 0u,
         us ? finished / blocks * 1000000u / us : 0u);
}

void bench() noexcept {
    constexpr uint32_t kDepths[] = {1u, 2u, 8u, 16u}, kSmallDepths[] = {1u, 8u, 31u};
    int mib = 0;
    if (!kpi_PE_parse_boot_argn("malum_ufs_bench", &mib, sizeof(mib)) || mib <= 0 || mib > 16384) return;
    const uint64_t blocks = static_cast<uint64_t>(mib) * 256u;
    if (blocks > g->core.policy.blocks) return;
    platform::ScopedIoLock guard(g->lock);
    for (const uint32_t depth : kDepths)
        if (!g->core.dead) bench_reads(blocks, kMaxBlocks, depth);
    for (const uint32_t depth : kSmallDepths)
        if (!g->core.dead) bench_reads(blocks / 64u, 1u, depth);
}

/* Null and the policy's window, or why the unit's GPT does not give one. */
const char *read_window(const Guid &wanted, WriteWindow &window) noexcept {
    constexpr size_t primary_bytes = static_cast<size_t>(kPrimaryBlocks) * kBlockBytes;
    auto *primary = static_cast<uint8_t *>(kpi_IOMallocData(primary_bytes));
    if (!primary) return "out of memory";
    const char *why = "the GPT cannot be read";
    if (own_transfer(false, 0u, kPrimaryBlocks)) {
        mem_copy(primary, g->bounce_va[0], primary_bytes);
        if (own_transfer(false, g->core.policy.blocks - kBackupBlocks, kBackupBlocks))
            why = find_window(primary, g->bounce_va[0], g->core.policy.blocks, wanted, window);
    }
    kpi_IOFreeData(primary, primary_bytes);
    return why;
}

/* Decide what macOS gets to see. False: nothing. The policy's window opens only here, as the last step. */
bool choose_disk(bool scratch) noexcept {
    Guid wanted = {};
    const DiskArg arg =
        mt6893_msdc::disk_argument(kpi_PE_boot_args(), wanted, "malum_ufs_write", "malum_ufs_read");
    if (arg == DiskArg::None) {
        g->disk = {0u, g->core.policy.blocks, false};
        klog("[UFS] showing the whole unit, read only\n");
        return true;
    }
    WriteWindow window;
    const char *why = "malum_ufs_read or malum_ufs_write is not one partition GUID";
    if (arg == DiskArg::Write && !kWriteBuild)
        why = "this build is read only";
    else if (arg != DiskArg::Invalid)
        why = read_window(wanted, window);
    if (!why && arg == DiskArg::Write && !g->core.policy.unit_writable) why = "the unit is write protected";
    if (!why)
        klog("[UFS] partition %u '%s', blocks %llu to %llu: %s\n", window.partition, window.name,
             window.first, window.last, arg == DiskArg::Write ? "WRITABLE" : "read only");
    if (!why && !scratch)
        why = own_transfer(false, window.first, 2u) ? find_nested_disk(g->bounce_va[0], window, g->disk)
                                                    : "the partition cannot be read";
    if (why) {
        klog("[UFS] no disk for macOS: %s\n", why);
        return false;
    }
    if (arg == DiskArg::Write) g->core.policy.window = window;
    if (!scratch) klog("[UFS] showing the disk in it: %llu blocks of 4096 bytes\n", g->disk.blocks);
    return true;
}

uint64_t pattern(uint64_t lba, uint32_t run, uint32_t i) noexcept {
    if (i % 8u < 3u) return mt6893_msdc::test_word(lba, run, i % 8u); /* mark, block number, run */
    return mt6893_msdc::test_word((lba << 3) | (i >> 6), run, i & 63u);
}

/* Write a range, flush, read it back. */
bool test_range(uint64_t lba, uint64_t count, uint32_t run) noexcept {
    auto *words = reinterpret_cast<uint64_t *>(g->bounce_va[0]);
    const char *bad = nullptr;
    uint64_t us = 0u;
    for (uint32_t pass = 0u; pass < 2u && !bad; ++pass) {
        const uint64_t start = now_usec();
        for (uint64_t done = 0u; done < count && !bad;) {
            const uint64_t left = count - done;
            const uint32_t blocks = left < kMaxBlocks ? static_cast<uint32_t>(left) : kMaxBlocks;
            if (pass != 0u && !own_transfer(false, lba + done, blocks)) bad = "the read failed";
            uint64_t different = 0u;
            for (uint32_t b = 0u; b < blocks && !bad; ++b)
                for (uint32_t i = 0u; i < 512u; ++i) {
                    uint64_t &word = words[b * 512u + i];
                    if (pass == 0u)
                        word = pattern(lba + done + b, run, i);
                    else
                        different |= word ^ pattern(lba + done + b, run, i);
                }
            if (different != 0u) bad = "DIFFERENT DATA";
            if (pass == 0u && !own_transfer(true, lba + done, blocks)) bad = "the write failed";
            done += blocks;
        }
        if (pass == 0u) {
            if (!bad && !flush()) bad = "the flush failed";
            us = now_usec() - start;
            mem_zero(g->bounce_va[0], kMaxRequestBytes);
        }
    }
    klog("[UFS] write test %llu:%llu %s, %llu us\n", lba, count, bad ? bad : "ok", us);
    return !bad;
}

/* How many writes around the window would be let through. refuse() is asked about all of them first, and nothing is tried
 * if it accepts even one. Then they go the normal way, where submit() has to stop them before refuse() sees them. */
uint32_t accepted_outside() noexcept {
    const Policy &p = g->core.policy;
    const WriteWindow &w = p.window;
    const struct {
        uint64_t lba;
        uint32_t blocks;
    } outside[] = {{0u, 1u},
                   {1u, 1u},
                   {2u, 4u},
                   {w.first - 1u, 1u},
                   {w.first - 1u, 2u},
                   {w.first - 1u, 256u},
                   {w.last, 2u},
                   {w.last - 63u, 128u},
                   {w.last + 1u, 1u},
                   {w.last + 1016u, 1u},
                   {w.last + 1017u, 1u},
                   {p.blocks - 8u, 7u},
                   {p.blocks - 1u, 1u}};
    uint32_t accepted = 0u;
    for (const auto &o : outside) {
        const Upiu u = read_write_upiu(0u, p.unit, true, false, static_cast<uint32_t>(o.lba), o.blocks);
        const TransferEntry e = transfer_entry(g->descriptors.phys, Direction::ToDevice, 1u);
        if (!refuse(e, u, 0u, g->descriptors.phys, 1u, o.blocks * kBlockBytes, p)) ++accepted;
    }
    if (accepted != 0u) return accepted;
    for (const auto &o : outside)
        if (own_transfer(true, o.lba, o.blocks)) ++accepted;
    return accepted;
}

void write_test(uint32_t run) noexcept {
    const WriteWindow &w = g->core.policy.window;
    if (kUserdataBuild) { /* over whatever is there, but not over a disk of macOS */
        if (!w.open || !own_transfer(false, w.first, 2u) || may_hold_macos(g->bounce_va[0])) {
            klog("[UFS] no write test: no window, or something of macOS is in it\n");
            return;
        }
    } else if (!mt6893_msdc::is_scratch(w) || w.last - w.first < 8191u) {
        klog("[UFS] no write test: needs a write window of 32 MiB or more named %s\n",
             mt6893_msdc::kScratchName);
        return;
    }
    const auto *words = reinterpret_cast<const uint64_t *>(g->bounce_va[0]);
    if (!own_transfer(false, w.first, 1u) || (words[0] == mt6893_msdc::kTestMark && words[2] == run)) {
        klog(
            "[UFS] no write test: the partition cannot be read or holds run %u already, use another number\n",
            run);
        return;
    }
    const uint32_t accepted = accepted_outside();
    klog("[UFS] write test run %u: %u of 13 writes outside the window accepted\n", run, accepted);
    bool ok = accepted == 0u;
    const uint64_t middle = w.first + (w.last - w.first) / 2u;
    const mt6893_msdc::Range ranges[] = {{w.first, 1u},        {w.first + 1u, 2u},    {w.first + 3u, 300u},
                                         {middle + 5u, 2048u}, {w.last - 127u, 127u}, {w.last, 1u}};
    for (const auto &r : ranges)
        ok = ok && test_range(r.lba, r.count, run);
    klog("[UFS] write test run %u %s\n", run, ok ? "PASSED" : "FAILED");
}

bool ensure_meta() noexcept {
    if (g_vptr) return true;
    void *mod = kpi_OSMetaClass_preModLoad("com.apple.driver.FairPlayIOKit");
    const bool ok = g_meta.init(kClassName, &kpi_gMetaClass_IOBlockStorageDevice, kInstanceSize, mc_alloc);
    if (mod) kpi_OSMetaClass_postModLoad(mod);
    if (!ok) return false;
    uint64_t *vptr = clone_vtable(kpi_vtable_IOBlockStorageDevice, kpi::kVtableSlotsIOBlockStorageDevice);
    if (!vptr) return false;
    set_vslot(vptr, kpi::kSlotDtorD1, dtor_noop);
    set_vslot(vptr, kpi::kSlotDtorD0, dtor_noop);
    set_vslot(vptr, kpi::kSlotGetMetaClass, mc_getMetaClass);
    set_vslot(vptr, kpi::kSlotBlkDoEjectMedia, blk_unsupported);
    set_vslot(vptr, kpi::kSlotBlkDoFormatMedia, blk_doFormatMedia);
    set_vslot(vptr, kpi::kSlotBlkDoGetFormatCapacities, blk_doGetFormatCapacities);
    set_vslot(vptr, kpi::kSlotBlkDoLockUnlockMedia, blk_unsupported_flag);
    set_vslot(vptr, kpi::kSlotBlkDoSynchronizeCache, blk_doSynchronizeCache);
    set_vslot(vptr, kpi::kSlotBlkGetVendorString, blk_getVendorString);
    set_vslot(vptr, kpi::kSlotBlkGetProductString, blk_getProductString);
    set_vslot(vptr, kpi::kSlotBlkGetRevisionString, blk_getRevisionString);
    set_vslot(vptr, kpi::kSlotBlkGetAdditionalInfo, blk_getAdditionalInfo);
    set_vslot(vptr, kpi::kSlotBlkReportBlockSize, blk_reportBlockSize);
    set_vslot(vptr, kpi::kSlotBlkReportEjectability, blk_report_false);
    set_vslot(vptr, kpi::kSlotBlkReportLockability, blk_report_false);
    set_vslot(vptr, kpi::kSlotBlkReportMaxValidBlock, blk_reportMaxValidBlock);
    set_vslot(vptr, kpi::kSlotBlkReportMediaState, blk_reportMediaState);
    set_vslot(vptr, kpi::kSlotBlkReportPollRequirements, blk_reportPollRequirements);
    set_vslot(vptr, kpi::kSlotBlkReportRemovability, blk_report_false);
    set_vslot(vptr, kpi::kSlotBlkReportWriteProtection, blk_reportWriteProtection);
    set_vslot(vptr, kpi::kSlotBlkGetWriteCacheState, blk_getWriteCacheState);
    set_vslot(vptr, kpi::kSlotBlkSetWriteCacheState, blk_unsupported_flag);
    set_vslot(vptr, kpi::kSlotBlkDoAsyncReadWrite, blk_doAsyncReadWrite);
    set_vslot(vptr, kpi::kSlotBlkDoSynchronize, blk_doSynchronize);
    g_vptr = vptr;
    return true;
}

/* rd=md0 and the like: the root is a RAM disk, so this unit must not take part in the search for it. */
bool root_is_ram_disk() noexcept {
    char rd[24] = {};
    return kpi_PE_parse_boot_argn("rd", rd, sizeof(rd) - 1) && rd[0] == 'm' && rd[1] == 'd';
}

bool publish_block_device() noexcept {
    if (!ensure_meta()) return false;
    void *obj = kpi_IOMallocData(kInstanceSize);
    if (!obj) return false;
    mem_zero(obj, kInstanceSize);
    kpi_IOBlockStorageDevice_ctor(obj, g_meta.as_meta());
    install_vptr(obj, g_vptr);
    kpi_OSMetaClass_instanceConstructed(g_meta.as_meta());
    if (!kpi_IOBlockStorageDevice_init(obj, nullptr)) return false;
    auto *svc = static_cast<IOService *>(obj);
    kpi_IORegistryEntry_setName(svc, kClassName, nullptr);
    kpi_IORegistryEntry_setPropStr(svc, "IOClass", kClassName);
    const struct {
        const char *key;
        uint64_t value;
    } limits[] = {{"IOMaximumByteCountRead", kMaxRequestBytes},
                  {"IOMaximumByteCountWrite", kMaxRequestBytes},
                  {"IOMaximumBlockCountRead", kMaxBlocks},
                  {"IOMaximumBlockCountWrite", kMaxBlocks},
                  {"IOMaximumSegmentCountRead", kMaxSegments},
                  {"IOMaximumSegmentCountWrite", kMaxSegments},
                  {"IOMaximumSegmentByteCountRead", kMaxSegmentBytes},
                  {"IOMaximumSegmentByteCountWrite", kMaxSegmentBytes},
                  {"IOCommandPoolSize", g->core.slot_count}};
    for (const auto &limit : limits)
        kpi_IORegistryEntry_setPropU64(svc, limit.key, limit.value, 64u);
    storage_props::publish(svc, {g->vendor, g->product, g->revision, nullptr, "Solid State",
                                 "Universal Flash Storage", "Internal"});
    IOService *resources = kpi_IOService_getResourceService();
    if (!resources || !kpi_IOService_attach(svc, resources) || !kpi_IOService_start(svc, resources))
        return false;
    g->svc = svc;
    if (g->disk.nested && !root_is_ram_disk()) {
        kpi_IOService_registerService(svc, 0u);
    } else {
        g->publish_deferred = true;
        klog("[UFS] not the startup disk: registering it after the root is found\n");
    }
    return true;
}

/* Memory that is used uncached may still have dirty lines from its former use in the caches, through the kernel's cached
 * view of all RAM. Written back later, they would overwrite a list. */
void zero_lists(const platform::UncachedDmaRegion &region, size_t bytes) noexcept {
    for (size_t at = 0u; at < bytes; at += kHostPageSize) {
        const size_t left = bytes - at;
        cpu_cache_clean_inv(reinterpret_cast<void *>(kpi_ml_static_ptovirt(region.phys + at)),
                            left < kHostPageSize ? left : kHostPageSize);
    }
    mem_zero(region.as<uint8_t>(), bytes);
    platform::dsb_sy();
}

bool allocate() noexcept {
    uint64_t ctr = 0u;
#ifdef MALUM_HOST_TEST
    ctr = MALUM_HOST_TEST;
#else
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
#endif
    const uint64_t granule = 4ULL << ((ctr >> 24) & 0xFu); /* the most that one write-back can touch */
    g->all_bounce = ((ctr >> 24) & 0xFu) == 0u || granule > kLine;
    g->lock = kpi_IOLockAlloc();
    if (!g->lock || !g_irq.enable() || !g->lists.alloc_combined(kListBytes) ||
        !g->descriptors.alloc_combined(static_cast<size_t>(kMaxSlots) * kDescriptorBytes))
        return false;
    zero_lists(g->lists, kListBytes);
    zero_lists(g->descriptors, static_cast<size_t>(kMaxSlots) * kDescriptorBytes);
    for (uint32_t i = 0u; i < kBounces; ++i) {
        if (!g->bounce[i].alloc(kMaxRequestBytes, kHostPageSize)) return false;
        g->bounce_va[i] =
            static_cast<uint8_t *>(kpi_IOBufferMemoryDescriptor_getBytesNoCopy(g->bounce[i].desc));
        if (!g->bounce_va[i]) return false;
    }
    g->extents = static_cast<Extent *>(kpi_IOMallocData(sizeof(Extent) * kMaxSegments * kMaxSlots));
    g->core.set_memory({g->lists.as<volatile uint8_t>(), g->lists.phys},
                       {g->descriptors.as<volatile uint8_t>(), g->descriptors.phys});
    return g->extents != nullptr;
}

/* The node that boards/experimental/retroid-pocket-4-pro/boot/pack.py adds: malum-regs holds the controller's address and size, and malum-generic is
 * there for a standard controller that any cold start works on (QEMU). */
bool read_node(uint64_t &phys, uint64_t &bytes, bool &generic) noexcept {
    const IORegistryPlane *plane = kpi_IORegistryEntry_getPlane("IODeviceTree");
    IORegistryEntry *node =
        plane ? kpi_IORegistryEntry_fromPath(kNode, plane, nullptr, nullptr, nullptr) : nullptr;
    if (!node) return false;
    bool ok = false;
    if (OSObject *regs = kpi_IORegistryEntry_copyProperty(node, "malum-regs")) {
        const OSObject *data = kpi_OSMetaClassBase_metaCast(regs, "OSData");
        if (data && kpi_OSData_getLength(data) == 16u) {
            uint64_t v[2];
            mem_copy(v, kpi_OSData_getBytesNoCopy(data), sizeof(v));
            phys = v[0];
            bytes = v[1];
            ok = phys != 0u && bytes >= 0x100u;
        }
        kpi_OSObject_release(regs);
    }
    OSObject *flag = kpi_IORegistryEntry_copyProperty(node, "malum-generic");
    generic = flag != nullptr;
    if (flag) kpi_OSObject_release(flag);
    kpi_OSObject_release(reinterpret_cast<const OSObject *>(node));
    return ok;
}

/* Vendor, product and revision without the blanks that fill them up. */
void take_names(const uint8_t *inquiry) noexcept {
    const auto take = [&](char *out, uint32_t from, uint32_t len) {
        uint32_t end = 0u;
        for (uint32_t i = 0u; i < len; ++i) {
            const uint8_t c = inquiry[from + i];
            out[i] = c >= 0x20u && c < 0x7Fu ? static_cast<char>(c) : ' ';
            if (out[i] != ' ') end = i + 1u;
        }
        out[end] = '\0';
    };
    take(g->vendor, 8u, 8u);
    take(g->product, 16u, 16u);
    take(g->revision, 32u, 4u);
}

bool start_unit(bool anew) noexcept {
    g->collector = kpi_current_thread(); /* until the thread runs */
    platform::ScopedIoLock guard(g->lock);
    uint8_t inquiry[kInquiryBytes] = {};
    if (!g->core.start(anew) || !g->core.identify(inquiry)) {
        klog("[UFS] no disk: %s\n", g->core.why);
        return false;
    }
    take_names(inquiry);
    klog("[UFS] '%s' '%s' '%s', UFS %#x, unit %u, %llu MiB, %u requests at once\n", g->vendor, g->product,
         g->revision, g->core.device_version(), static_cast<uint32_t>(g->core.policy.unit),
         g->core.policy.blocks >> 8, g->core.slot_count);
    klog("[UFS] link: gear %u/%u, lanes %u/%u, series %u, mode %#x\n", g->core.link_attribute(kPaTxGear),
         g->core.link_attribute(kPaRxGear), g->core.link_attribute(kPaActiveTxLanes),
         g->core.link_attribute(kPaActiveRxLanes), g->core.link_attribute(kPaHsSeries),
         g->core.link_attribute(kPaPowerMode));
    return true;
}

void start_interrupt(bool generic) noexcept {
    if (!boot_flag("malum_ufs_irq", true)) return;
    if (!generic) { /* AppleARMGICv3 leaves the target as it finds it. macOS starts on core 0. */
        MmioRegion gicd;
        const uint32_t route = mt6893_usb::gicd_route(kUfsInterrupt);
        if (!gicd.map(mt6893_usb::kGicdPhys, 0x10000u)) return;
        if (gicd.rd32(route) != 0u) gicd.wr32(route, 0u);
    }
    g->interrupts = take_interrupt(kNode, 0, handle_interrupt, nullptr) != nullptr;
    if (!g->interrupts) klog("[UFS] no interrupt: polling\n");
}

/* A failed start must not leave a controller that still writes to memory of ours. */
void leave() noexcept {
    platform::ScopedIoLock guard(g->lock);
    g->core.policy.window = {};
    if (!g->core.shut_down()) klog("[UFS] the controller does not become idle\n");
}

} // namespace

bool register_service() noexcept {
    if (!boot_flag("malum_ufs", false)) return false;
    ufs_journal::start();
    uint64_t phys = 0u, bytes = 0u;
    bool generic = false;
    if (!read_node(phys, bytes, generic)) {
        klog("[UFS] off: no %s in the device tree\n", kNode);
        return false;
    }
    if (!generic && (phys != kUfsPhys || bytes != kUfsBytes)) return false;
    void *memory = kpi_IOMallocData(sizeof(Driver));
    if (!memory) return false;
    g = new (memory) Driver{};
    if (!allocate() || !g->core.host.regs.map(phys, bytes)) {
        klog("[UFS] out of memory\n");
        return false;
    }
    KernelHost &host = g->core.host;
    const bool cold = generic || boot_flag("malum_ufs_cold", false);
    host.generic = generic;
    host.restart = cold_start_allowed(cold);
    int gear = static_cast<int>(kMaxGear);
    if (kpi_PE_parse_boot_argn("malum_ufs_gear", &gear, sizeof(gear)) && (gear < 0 || gear > 4)) gear = 0;
    host.max_gear = static_cast<uint32_t>(gear);
    klog(kUserdataBuild    ? "[UFS] userdata build, writes only there\n"
         : kWriteBuild     ? "[UFS] build with writes\n"
         : kLinkStartBuild ? "[UFS] link-start build, no data writes\n"
                           : "[UFS] read-only build\n"); /* pack.py looks for the texts */
    if (cold && !host.restart) klog("[UFS] this build does not start a link\n");
    /* What the bootloader's link has for a gear, and what it left in the lists, is not known. */
    const bool foreign = !generic && mt6893_safety::without_linux();
    const bool anew = !generic && (!host.link_from_linux() || foreign);
    if (anew) {
        if (foreign && !host.restart)
            klog(
                "[UFS] off: after the bootloader the link has to start anew, which needs malum_ufs_cold=1\n");
        if (!host.restart) return false;
        klog("[UFS] starting the link anew%s\n", foreign ? ", whatever the bootloader left" : "");
        host.nap(50u); /* for the console, see show_state() */
        const bool clocks = host.open_clocks();
        if (clocks) host.show("as it was left (enable, status)");
        if (!clocks || !g->core.wake()) {
            klog("[UFS] no disk: the UFS host does not wake up\n");
            return false;
        }
    }
    if (!start_unit(anew)) return false;
    check_ranges();
    bench();
    const uint32_t run = mt6893_msdc::test_run_argument(kpi_PE_boot_args(), "malum_ufs_write_test");
    if (!choose_disk(run != 0u)) {
        leave();
        return false;
    }
    if (run != 0u) {
        write_test(run);
        print_counters("write test");
        leave();
        return false;
    }
    start_interrupt(generic);
    int fault_s = 0; /* a number is stored as 32 bits, whatever the buffer */
    if (kpi_PE_parse_boot_argn("malum_ufs_fault", &fault_s, sizeof(fault_s)) && fault_s > 0)
        g->fault_us = now_usec() + static_cast<uint64_t>(fault_s) * 1000000u;
    if (!kpi_IOCreateThread(collector, nullptr) || !publish_block_device()) {
        klog("[UFS] could not publish the disk\n");
        return false;
    }
    return true;
}

/* For the end of a halt or restart. The collector does the work, so that a stuck device cannot hold up the caller. */
bool quiesce(uint32_t wait_ms) noexcept {
    if (!g || !g->running) return true;
    __atomic_store_n(&g->closing, true, __ATOMIC_RELEASE);
    for (uint32_t waited = 0u; !__atomic_load_n(&g->stopped, __ATOMIC_ACQUIRE); ++waited) {
        if (waited >= wait_ms) return false;
        g_irq.signal();
        kpi_IOSleep(1u);
    }
    return true;
}

bool take_use(mt6893_msdc::DiskUse &out) noexcept {
    if (!g || !g->running) return false;
    platform::ScopedIoLock guard(g->lock);
    out = g->use;
    g->use.longest_us = 0u;
    return true;
}

void root_device_resolved() noexcept {
    if (!g || !g->publish_deferred) return;
    g->publish_deferred = false;
    kpi_IOService_registerService(g->svc, 0u);
}

} // namespace malum::mt6893_ufs
