// SPDX-License-Identifier: MIT
/* The kernel extension's SD, I2C and power chip drivers without a kernel: MMU off, one core, no interrupts. The drivers are the
 * very same files. Here are the few kernel calls that they need, and what the first stage asks of them (bare.h).
 * Physical addresses are used as they are, and with the MMU off nothing is cached: all memory is of the Device type. There the
 * MT6893 answers the processor's atomic instructions with an abort, also in RAM. One core without interrupts does not need them. */
#include <stddef.h>
#include <stdint.h>

#include "bare.h"
#include "store.h"

namespace {
/* The barriers keep the order that the drivers ask for, also between two blocks of registers. */
template <typename T> __remove_cv(T) plain_load(T *at) noexcept {
    const __remove_cv(T) v = *static_cast<const volatile T *>(at);
    __asm__ volatile("dmb sy" ::: "memory");
    return v;
}
template <typename T, typename V> void plain_store(T *at, V v) noexcept {
    __asm__ volatile("dmb sy" ::: "memory");
    *static_cast<volatile T *>(at) = static_cast<T>(v);
    __asm__ volatile("dmb sy" ::: "memory");
}
template <typename T, typename V> T plain_exchange(T *at, V v) noexcept {
    const T old = plain_load(at);
    plain_store(at, v);
    return old;
}
template <typename T, typename V> T plain_add(T *at, V v) noexcept {
    plain_store(at, plain_load(at) + v);
    return plain_load(at);
}
} // namespace
/* For the drivers below. pack_stage1.py looks for what is missing here. */
#define __atomic_load_n(at, order) plain_load(at)
#define __atomic_store_n(at, v, order) plain_store(at, v)
#define __atomic_exchange_n(at, v, order) plain_exchange(at, v)
#define __atomic_add_fetch(at, v, order) plain_add(at, v)
#define __atomic_sub_fetch(at, v, order) plain_add(at, 0u - (v))

#include "mt6893_i2c.cpp"
#include "mt6893_msdc.cpp"
#include "mt6893_pmic.cpp"
#include "mt6893_sd_power.cpp"

using namespace malum;

namespace {
constexpr size_t kPoolBytes =
    0x20000u; /* the bus's buffer; the card's descriptors and a buffer for small reads */
alignas(kHostPageSize) uint8_t g_pool[kPoolBytes];
size_t g_pool_used;
struct Allocation {
    uint8_t *data;
    size_t bytes;
} g_allocations[4];
uint32_t g_allocated;
alignas(64) uint8_t g_bounce[0x10000]; /* small reads only: card.inc */
alignas(64) mt6893_msdc::DescriptorSet g_descriptors;

void number(uint64_t v, uint32_t base, bool prefix) {
    char digits[21];
    uint32_t n = 0u;
    do {
        digits[n++] = "0123456789abcdef"[v % base];
        v /= base;
    } while (v != 0u);
    if (prefix) {
        put('0');
        put('x');
    }
    while (n != 0u)
        put(digits[--n]);
}
} // namespace

/* The drivers' messages: %s %c %d %u %x and %llu, with '#', all the arguments as 64 bits. */
extern "C" void malum::malum_darwin_iolog_tramp(const char *fmt, const uint64_t *args, size_t count) {
    size_t next = 0u;
    for (; *fmt; ++fmt) {
        if (*fmt != '%') {
            put(*fmt);
            continue;
        }
        bool prefix = false;
        uint32_t longs = 0u;
        for (++fmt; *fmt == '#' || *fmt == 'l' || *fmt == 'z' || (*fmt >= '0' && *fmt <= '9'); ++fmt) {
            prefix = prefix || *fmt == '#';
            longs += *fmt == 'l' || *fmt == 'z';
        }
        if (*fmt == '%' || next == count) {
            put('%');
            if (!*fmt) return;
            continue;
        }
        uint64_t v = args[next++];
        switch (*fmt) {
        case 's':
            for (const char *s = v ? reinterpret_cast<const char *>(v) : "(null)"; *s; ++s)
                put(*s);
            break;
        case 'c':
            put(static_cast<char>(v));
            break;
        case 'd':
            if (longs == 0u) v = static_cast<uint64_t>(static_cast<int32_t>(v));
            if (static_cast<int64_t>(v) < 0) {
                put('-');
                v = 0u - v;
            }
            number(v, 10u, false);
            break;
        case 'x':
            number(longs ? v : static_cast<uint32_t>(v), 16u, prefix);
            break;
        default:
            number(longs ? v : static_cast<uint32_t>(v), 10u, false);
        }
    }
}

namespace malum {
extern "C" {
void kpi_IOSleep(unsigned ms) {
    const uint64_t end = now_us() + ms * 1000ULL;
    while (now_us() < end) {
    }
}
void kpi_IODelay(unsigned us) {
    udelay(us);
}
void kpi_clock_get_uptime(uint64_t *t) {
    *t = now_us();
}
void kpi_absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns) {
    *ns = t * 1000u;
}
void kpi_nanoseconds_to_absolutetime(uint64_t ns, uint64_t *t) {
    *t = ns / 1000u;
}
int kpi_assert_wait_deadline(void *, uint32_t, uint64_t deadline) {
    while (now_us() < deadline) {
    }
    return 0; /* awake again: nobody has to block */
}
int kpi_thread_block(void (*)(void *, int)) {
    return 0;
}
uintptr_t kpi_ml_io_map(uint64_t pa, uint64_t) {
    return static_cast<uintptr_t>(pa);
}
int kpi_PE_parse_boot_argn(const char *, void *, int) {
    return 0;
}
IOBufferMemoryDescriptor *kpi_IOBufferMemoryDescriptor_withOptions(IOOptionBits, size_t bytes, size_t) {
    bytes = (bytes + kHostPageSize - 1u) & ~(kHostPageSize - 1u);
    if (g_allocated == 4u || bytes > kPoolBytes - g_pool_used) return nullptr;
    Allocation &a = g_allocations[g_allocated++];
    a = {g_pool + g_pool_used, bytes};
    g_pool_used += bytes;
    return reinterpret_cast<IOBufferMemoryDescriptor *>(&a);
}
void *kpi_IOBufferMemoryDescriptor_getBytesNoCopy(IOBufferMemoryDescriptor *d) {
    return reinterpret_cast<Allocation *>(d)->data;
}
IOReturn kpi_IOGeneralMemoryDescriptor_prepare(IOMemoryDescriptor *, IODirection) {
    return kIOReturnSuccess;
}
IOReturn kpi_IOGeneralMemoryDescriptor_complete(IOMemoryDescriptor *, IODirection) {
    return kIOReturnSuccess;
}
addr64_t kpi_IOGeneralMemoryDescriptor_getPhysicalSegment(IOMemoryDescriptor *d, IOByteCount at,
                                                          IOByteCount *length, IOOptionBits) {
    const Allocation &a = *reinterpret_cast<Allocation *>(d);
    if (length) *length = a.bytes - at;
    return reinterpret_cast<uintptr_t>(a.data) + at;
}
void kpi_bzero(void *at, size_t bytes) {
    for (volatile uint8_t *p = static_cast<uint8_t *>(at); bytes != 0u; --bytes)
        *p++ = 0u;
}
void kpi_OSObject_release(const OSObject *) {}
}
} // namespace malum

namespace {
uint64_t dma_address(const void *at) noexcept {
    return reinterpret_cast<uintptr_t>(at);
}
} // namespace

#include "card.inc"
static_assert(sizeof(g_bounce) == kSmallBlocks * mt6893_msdc::kBlockSize);

/* The keypad's bit 1, 0 while the key is down. The bootloader leaves the block scanning. */
extern "C" int vol_down(void) {
    MmioRegion keypad;
    return keypad.map(0x10010000ULL, 0x1000u) && (keypad.rd16(0x24u) & 1u) != 0u &&
           (keypad.rd16(0x04u) & 2u) == 0u;
}

/* The MT6359's clock: seconds, minutes, hours, day, weekday, month, year since 1900. Registers from Linux's
 * include/linux/mfd/mt6397/rtc.h (GPL-2.0), no code taken. The days are days_from_civil by Howard Hinnant, public domain. */
extern "C" uint64_t clock_chip(void) {
    mt6893_pmic::Session chip(100u);
    uint16_t v[7] = {}, again = 0u;
    for (uint32_t attempt = 0u; attempt < 3u; ++attempt) {
        bool ok = true;
        for (uint32_t i = 0u; i < 7u; ++i)
            ok = ok && chip.read(0x592u + i * 2u, v[i]);
        if (!ok || !chip.read(0x592u, again)) return 0u;
        if (again >= v[0]) break; /* no carry in between */
    }
    const uint32_t s = v[0] & 63u, m = v[1] & 63u, h = v[2] & 31u, d = v[3] & 31u, month = v[5] & 15u;
    uint32_t y = 1900u + (v[6] & 127u);
    if (s > 59u || m > 59u || h > 23u || d < 1u || month < 1u || month > 12u || y < 2026u) return 0u;
    const uint32_t shifted = month > 2u ? month - 3u : month + 9u; /* years from March */
    y -= month <= 2u;
    const uint64_t days =
        365ULL * y + y / 4u - y / 100u + y / 400u + (153u * shifted + 2u) / 5u + d - 1u - 719468u;
    return ((days * 24u + h) * 60u + m) * 60u + s;
}

#ifdef RECORD
#include "record.inc"
#endif
