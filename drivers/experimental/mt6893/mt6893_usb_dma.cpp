// SPDX-License-Identifier: MIT
/* DMA of the MT6893's USB controller for Apple's USB stack. It addresses all of RAM one to one but does not snoop
 * the caches, which Apple's driver and this kernel's cache maintenance (a bare dsb) take for granted. As in
 * docs/APPLE-USB-STACK.md, "Cache coherency": the controller's own structures become uncached, and data buffers are
 * cleaned before and invalidated after each transfer. Input buffers that share a cache line with something else are
 * replaced for the transfer (mt6893_usb_bounce.hpp).
 *
 * About half of this is from Malum's drivers/rp1/apple_usb.cpp (cam396, MIT): the hooks of IODMACommand and of the
 * USB stack's buffers, and the cache care behind them. That file's DMA part follows Pectin's pull request 19
 * (github.com/Cosmo/pectin, 0fdb947) by Cosmo, MIT: licenses/pectin.txt. The ROCK 5B port (pull request 57 of Project
 * Malum) by Sven Guenther (0x6e3078, MIT) has the same hooks and was used as well. */

#include <stddef.h>
#include <stdint.h>

#include "mt6893_usb_bounce.hpp"
#include "mt6893_usb_proto.hpp"
#include "vma2_kpi.hpp"

extern "C" {
bool kpi_IODMACommand_OutputHost64(void *target, uint64_t address, uint64_t length, void *segments,
                                   uint32_t index);
uint64_t kpi_IOMemoryDescriptor_getPhysicalAddress(void *md);
void *kpi_AppleUSBHostDMABufferMemoryDescriptor_inTaskWithOptions(void *task, uint32_t options,
                                                                  size_t capacity, size_t alignment,
                                                                  uint32_t address_bits, void *mapper);
malum::IOReturn kpi_IOSetProcessorCacheMode(malum::task_t task, uintptr_t address, uint64_t length,
                                            uint32_t cache_mode);
extern malum::task_t kpi_kernel_task;
uintptr_t kpi_ml_static_ptovirt(uint64_t paddr);
void kpi_IOBufferMemoryDescriptor_setLength(malum::IOBufferMemoryDescriptor *self, size_t length);
/* The functions behind the hooks, entered after their first instruction. */
malum::IOReturn malum_mt6893_dma_prepare(void *command, uint64_t offset, uint64_t length, bool flush,
                                         bool synchronize);
malum::IOReturn malum_mt6893_dma_synchronize(void *command, uint32_t options);
malum::IOReturn malum_apple_usb_incoherent_io(void *md, uint32_t op, uint64_t offset, uint64_t length);
}

namespace malum::mt6893_usb {
namespace {

constexpr uint32_t kIOWriteCombineCache = 4u;
constexpr uint32_t kIOMemoryIncoherentIOFlush = 1u; /* the other operation is a store, before a transfer */
constexpr uint32_t kIOMemoryIncoherentIOStore = 2u;
constexpr uint32_t kIOMemoryMapperNone = 0x800u;

using GetSegment = uint64_t (*)(void *, uint64_t, uint64_t *, uint32_t);

void maintain(uintptr_t va, uint64_t len, bool invalidate) noexcept {
    uint64_t ctr = 0u;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const uint64_t line = 4ULL << ((ctr >> 16) & 0xFu);
    __asm__ volatile("dsb sy" ::: "memory");
    for (uintptr_t p = va & ~(line - 1u); p < va + len; p += line) {
        if (invalidate)
            __asm__ volatile("dc civac, %0" ::"r"(p) : "memory");
        else
            __asm__ volatile("dc cvac, %0" ::"r"(p) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

/* Not every descriptor that comes here is RAM. */
void maintain_phys(uint64_t pa, uint64_t len, bool invalidate) noexcept {
    if (!dma_in_ram(pa, len)) return;
    while (len != 0u) {
        const uint64_t to_page_end = kHostPageSize - (pa & (kHostPageSize - 1u));
        const uint64_t n = len < to_page_end ? len : to_page_end;
        maintain(kpi_ml_static_ptovirt(pa), n, invalidate);
        pa += n;
        len -= n;
    }
}

/* The allocator cleared the pages through the cache: write that back before the mapping changes. */
bool make_uncached(void *md, size_t capacity) noexcept {
    const uintptr_t va = reinterpret_cast<uintptr_t>(
        kpi_IOBufferMemoryDescriptor_getBytesNoCopy(static_cast<IOBufferMemoryDescriptor *>(md)));
    constexpr size_t mask = kHostPageSize - 1u;
    if (va == 0u || (va & mask) != 0u || capacity == 0u || capacity > SIZE_MAX - mask) return false;
    const uint64_t len = (capacity + mask) & ~mask;
    maintain(va, len, true);
    const IOReturn r = kpi_IOSetProcessorCacheMode(kpi_kernel_task, va, len, kIOWriteCombineCache);
    maintain(va, len, true);
    return r == kIOReturnSuccess;
}

struct Kernel {
    static uint32_t direction(void *md) noexcept {
        return static_cast<uint32_t>(
            kpi_IOMemoryDescriptor_getDirection(static_cast<IOMemoryDescriptor *>(md)));
    }
    static uint64_t walk(void *md, uint64_t offset, uint64_t &segment) noexcept {
        void *const *vt = *static_cast<void *const *const *>(md);
        return reinterpret_cast<GetSegment>(vt[kpi::kSlotMdGetPhysicalSegment])(md, offset, &segment,
                                                                                kIOMemoryMapperNone);
    }
    static IOReturn prepare(void *command, uint64_t offset, uint64_t length, bool synchronize) noexcept {
        return malum_mt6893_dma_prepare(command, offset, length, true, synchronize);
    }
    static void copy_out(void *command) noexcept { malum_mt6893_dma_synchronize(command, kDirectionOut); }
    static void store(void *md, uint64_t length) noexcept {
        malum_apple_usb_incoherent_io(md, kIOMemoryIncoherentIOStore, 0u, length);
    }
    static void unprotected(uint64_t offset, uint64_t length) noexcept {
        static uint32_t s_seen;
        if (__atomic_fetch_add(&s_seen, 1u, __ATOMIC_RELAXED) == 0u)
            klog("[MT6893-USB] input of %llu bytes at offset %llu shares a cache line and is not protected\n",
                 static_cast<unsigned long long>(length), static_cast<unsigned long long>(offset));
    }
};

} // namespace
} // namespace malum::mt6893_usb

using namespace malum;
using namespace malum::mt6893_usb;

#define MALUM_HOOK __attribute__((section(".text.malum_hooks"), used))

extern "C" MALUM_HOOK bool malum_apple_usb_output_host64(void *target, uint64_t address, uint64_t length,
                                                         void *segments, uint32_t index) {
    maintain_phys(address, length, true);
    return kpi_IODMACommand_OutputHost64(target, address, length, segments, index);
}

extern "C" MALUM_HOOK uint64_t malum_apple_usb_get_physical_address(void *md) {
    return kpi_IOMemoryDescriptor_getPhysicalAddress(md);
}

extern "C" MALUM_HOOK void *malum_apple_usb_dma_buffer(void *task, uint32_t options, size_t capacity,
                                                       size_t alignment, uint32_t address_bits,
                                                       void *mapper) {
    void *md = kpi_AppleUSBHostDMABufferMemoryDescriptor_inTaskWithOptions(task, options, capacity, alignment,
                                                                           address_bits, mapper);
    if (md && task == kpi_kernel_task && !make_uncached(md, capacity)) {
        klog("[MT6893-USB] could not make a DMA buffer of %llu bytes uncached\n",
             static_cast<unsigned long long>(capacity));
        kpi_OSObject_release(static_cast<OSObject *>(md));
        return nullptr;
    }
    return md;
}

/* IOMemoryDescriptor::performOperation, operations 1 and 2 */
extern "C" MALUM_HOOK IOReturn malum_apple_usb_incoherent_io(void *md, uint32_t op, uint64_t offset,
                                                             uint64_t length) {
    using GetLength = uint64_t (*)(void *);
    void *const *vt = *static_cast<void *const *const *>(md);
    const uint64_t total = reinterpret_cast<GetLength>(vt[kpi::kSlotMdGetLength])(md);
    const auto get_segment = reinterpret_cast<GetSegment>(vt[kpi::kSlotMdGetPhysicalSegment]);
    if (offset >= total) return kIOReturnSuccess;
    if (length > total - offset) length = total - offset;
    while (length != 0u) {
        uint64_t segment = 0u;
        const uint64_t pa = get_segment(md, offset, &segment, kIOMemoryMapperNone);
        if (pa == 0u || segment == 0u) return kIOReturnIOError;
        if (segment > length) segment = length;
        maintain_phys(pa, segment, op == kIOMemoryIncoherentIOFlush);
        offset += segment;
        length -= segment;
    }
    return kIOReturnSuccess;
}

extern "C" MALUM_HOOK IOReturn malum_mt6893_usb_prepare(void *command, uint64_t offset, uint64_t length, bool,
                                                        bool synchronize) {
    Kernel kernel;
    return prepare_command(kernel, command, offset, length, synchronize);
}

/* IODMACommand::synchronize(In) copies the data back: drop what the cache may have fetched meanwhile. */
extern "C" MALUM_HOOK IOReturn malum_mt6893_usb_synchronize(void *command, uint32_t options) {
    const DmaCommand c{command};
    if ((options & 3u) == kDirectionIn && c.active() != 0u && c.copy())
        malum_apple_usb_incoherent_io(c.copy(), kIOMemoryIncoherentIOFlush, 0u, c.prepared_length());
    return malum_mt6893_dma_synchronize(command, options);
}

/* AppleUSBHostControllerDMACommand::createCopyBuffer: whole pages, so that no line is shared again. */
extern "C" MALUM_HOOK void *malum_mt6893_usb_copy_buffer_hook(void *, uint32_t direction, uint64_t length) {
    constexpr uint64_t mask = kHostPageSize - 1u;
    if (length == 0u || length > SIZE_MAX - mask) return nullptr;
    static uint32_t s_seen;
    if (__atomic_fetch_add(&s_seen, 1u, __ATOMIC_RELAXED) == 0u)
        klog("[MT6893-USB] first input through a copy buffer: %llu bytes\n",
             static_cast<unsigned long long>(length));
    IOBufferMemoryDescriptor *md =
        kpi_IOBufferMemoryDescriptor_withOptions(direction, (length + mask) & ~mask, kHostPageSize);
    if (md) kpi_IOBufferMemoryDescriptor_setLength(md, length);
    return md;
}

/* USB commands are the ones with our segment function: mark them non-coherent and let them flush. */
__asm__(".pushsection .text.malum_hooks,\"ax\"\n"
        ".p2align 2\n"
        ".globl malum_apple_usb_setspec_hook\n"
        "malum_apple_usb_setspec_hook:\n"
        "  adrp x16, malum_apple_usb_output_host64\n"
        "  add  x16, x16, :lo12:malum_apple_usb_output_host64\n"
        "  cmp  x1, x16\n"
        "  b.ne 1f\n"
        "  and  w3, w3, #0xfffffff0\n"
        "  orr  w3, w3, #2\n"
        "1:\n"
        "  b    kpi_IODMACommand_setSpecification + 4\n"
        "\n"
        ".globl malum_apple_usb_prepare_hook\n"
        "malum_apple_usb_prepare_hook:\n"
        "  ldr  x16, [x0, #80]\n"
        "  adrp x17, malum_apple_usb_output_host64\n"
        "  add  x17, x17, :lo12:malum_apple_usb_output_host64\n"
        "  cmp  x16, x17\n"
        "  b.eq malum_mt6893_usb_prepare\n"
        ".globl malum_mt6893_dma_prepare\n"
        "malum_mt6893_dma_prepare:\n"
        "  b    kpi_IODMACommand_prepare + 4\n"
        "\n"
        ".globl malum_mt6893_usb_synchronize_hook\n"
        "malum_mt6893_usb_synchronize_hook:\n"
        "  ldr  x16, [x0, #80]\n"
        "  adrp x17, malum_apple_usb_output_host64\n"
        "  add  x17, x17, :lo12:malum_apple_usb_output_host64\n"
        "  cmp  x16, x17\n"
        "  b.eq malum_mt6893_usb_synchronize\n"
        ".globl malum_mt6893_dma_synchronize\n"
        "malum_mt6893_dma_synchronize:\n"
        "  b    kpi_IODMACommand_synchronize + 4\n"
        "\n"
        ".globl malum_apple_usb_complete_hook\n"
        "malum_apple_usb_complete_hook:\n"
        "  ldr  x16, [x0, #80]\n"
        "  adrp x17, malum_apple_usb_output_host64\n"
        "  add  x17, x17, :lo12:malum_apple_usb_output_host64\n"
        "  cmp  x16, x17\n"
        "  b.ne 1f\n"
        "  mov  w1, #1\n"
        "1:\n"
        "  ldr  w8, [x0, #104]\n"
        "  b    kpi_IODMACommand_complete + 4\n"
        "\n"
        ".globl malum_apple_usb_perfop_hook\n"
        "malum_apple_usb_perfop_hook:\n"
        "  sub  w16, w1, #1\n"
        "  cmp  w16, #1\n"
        "  b.ls malum_apple_usb_incoherent_io\n"
        "  b    kpi_IOMemoryDescriptor_performOperation + 4\n"
        "\n"
        /* Bus addresses are CPU addresses: nothing to change. */
        ".globl malum_apple_usb_dmabuf_segment_hook\n"
        "malum_apple_usb_dmabuf_segment_hook:\n"
        "  b    kpi_AppleUSBHostDMABufferMemoryDescriptor_getPhysicalSegment + 4\n"
        ".popsection\n");
