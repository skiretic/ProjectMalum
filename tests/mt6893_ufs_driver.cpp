// SPDX-License-Identifier: MIT
/* Host test of the macOS part of the UFS driver: the real mt6893_ufs.cpp with a stand-in for the kernel, on
 * ufs_model.hpp. Memory has two sides, as on the device: what the CPU sees through its cache, and what the controller
 * sees. One host thread plays the callers and the collector in turn. With TEST_READ_ONLY it tests the build for the device. */
#ifdef TEST_LINK_START
#define MALUM_UFS_LINK_START
#elif defined(TEST_USERDATA)
#define MALUM_UFS_USERDATA
#elif !defined(TEST_READ_ONLY)
#define MALUM_UFS_WRITES
#endif
#include <algorithm>
#include <functional>
#include <sstream>

#include "ufs_gpt.hpp"
#include "mt6893_ufs_chip.hpp"
#include "ufs_model.hpp"
#include "vma2_kpi.hpp"

static int g_failures = 0;
#define CHECK(c)                                                                                             \
    do {                                                                                                     \
        if (!(c)) {                                                                                          \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                                \
            ++g_failures;                                                                                    \
        }                                                                                                    \
    } while (0)

using ufsmodel::Fault;
using ufsmodel::kBlock;

namespace world {
constexpr uint64_t kUfs = 0x10000000ULL;
ufsmodel::Model *ufs;
ufsmodel::Chip *chip; /* everything around it; null: only what a takeover looks at */
std::vector<uint8_t> cpu,
    clean; /* the CPU's view, and what each line held when both sides were last the same */
size_t used;
uint32_t top_mux, infra_gates, ref_clock = 3, link = 2, other_writes;
bool in_quiesce = false;
bool combined = true; /* the kernel maps memory uncached if asked */
bool generic = true, node = true, irq_works = true, registered, locked;
bool without_linux = false; /* the first bootloader has started macOS */
std::string args, log;
int thread = 1; /* 1: a caller, 2: the collector */
malum::IOInterruptHandlerFn handler;
std::function<void()> collector_round;

uint32_t read(uint64_t pa) {
    if (chip) return chip->read(pa);
    if (pa == 0x100000D0ULL && !generic) return top_mux;
    if (pa == 0x100010ACULL && !generic) return infra_gates;
    if (pa >= 0x0C000000ULL && pa < 0x0C010000ULL && !generic) return 1; /* the interrupt's route */
    const uint64_t base = generic ? kUfs : 0x11270000ULL;
    CHECK(pa >= base && pa < base + 0x2300);
    if (!generic && (top_mux >> 23 & 1u || infra_gates & 0x10002800u)) {
        CHECK(!"a register behind a stopped clock: the bus would hang");
        return 0;
    }
    if (pa - base == 0x144) return ref_clock;
    if (pa - base == 0x22C8) return link << 28;
    return ufs->rd(static_cast<uint32_t>(pa - base));
}
uint64_t evictions; /* not 0: before each register write some lines are written back */
void evict(uint64_t seed, uint32_t one_in = 4);
void write(uint64_t pa, uint32_t v) {
    if (chip) return chip->write(pa, v);
    if (!generic && pa >= 0x0C000000ULL && pa < 0x0C010000ULL) return; /* the interrupt's route */
    const uint64_t base = generic ? kUfs : 0x11270000ULL;
    if (pa < base || pa >= base + 0x2300) {
        CHECK(!"a write outside the UFS block");
        return;
    }
    if (pa - base == 0x22C0) return;
    if (pa - base > 0xA0) ++other_writes;
    if (evictions) evict(++evictions, 40);
    ufs->wr(static_cast<uint32_t>(pa - base), v);
}
void cache_clean(void *va, size_t len) {
    const size_t start = static_cast<size_t>(static_cast<uint8_t *>(va) - cpu.data());
    CHECK(start < cpu.size() && len <= cpu.size() - start);
    for (size_t at = start & ~size_t{63}; at < start + len; at += 64) {
        uint8_t *c = &cpu[at], *d = ufs->ram.get() + at;
        if (std::memcmp(c, &clean[at], 64))
            std::memcpy(d, c, 64);
        else
            std::memcpy(c, d, 64);
        std::memcpy(&clean[at], c, 64);
    }
}
/* The CPU may drop or write back any line at any time. */
void evict(uint64_t seed, uint32_t one_in) {
    std::mt19937_64 rnd(seed);
    for (size_t at = 0; at < used; at += 64)
        if (rnd() % one_in == 0) cache_clean(&cpu[at], 64);
}
} // namespace world

namespace malum {
struct FakeMmio {
    uint64_t base = 0u;
    bool map(uint64_t pa, size_t) {
        base = pa;
        return true;
    }
    uint32_t rd32(uint32_t off) const { return world::read(base + off); }
    void wr32(uint32_t off, uint32_t v) const { world::write(base + off, v); }
};
inline void test_cache_clean(void *va, size_t len) noexcept {
    world::cache_clean(va, len);
}
inline void test_delay(uint32_t us) noexcept {
    world::ufs->now += us;
}
inline uint64_t test_firmware(uint64_t service, uint64_t op, uint64_t a, uint64_t b) noexcept {
    if (world::chip) return world::chip->firmware(service, op, a, b);
    CHECK(!"a firmware call");
    return ~0ULL;
}
inline uint32_t test_attribute(const void *va) noexcept {
    const auto *p = static_cast<const uint8_t *>(va), *ram = world::ufs->ram.get();
    return p >= ram && p < ram + ufsmodel::Model::kRamBytes ? 0x44u : 0xFFu;
}
struct IOLock {
    bool held;
};
struct IOSimpleLock {
    int unused;
};
struct OSMetaClass {
    uint8_t bytes[64];
};
struct IOMemoryDescriptor {
    void *const *vtable;
    struct Piece {
        uint64_t pa, len;
    };
    std::vector<Piece> pieces;
    IODirection direction;
    bool has_segments = true;
    uint64_t length() const {
        uint64_t n = 0;
        for (auto &p : pieces)
            n += p.len;
        return n;
    }
    uint8_t *byte(uint64_t at) const { /* the CPU's view */
        for (auto &p : pieces) {
            if (at < p.len) return &world::cpu[p.pa + at - world::ufs->ram_base];
            at -= p.len;
        }
        std::abort();
    }
};
} // namespace malum
#define MmioRegion FakeMmio
#define udelay test_delay
#define cpu_cache_clean_inv test_cache_clean
#define memory_attribute test_attribute
#define MALUM_HOST_TEST 0x84448004u
#include "../drivers/experimental/mt6893/mt6893_ufs.cpp"

using namespace malum;
namespace drv = malum::mt6893_ufs;
bool malum::mt6893_safety::without_linux() noexcept {
    return world::without_linux;
}
void malum::ufs_journal::start() noexcept {} /* mt6893_ufs_journal.cpp */

static uint64_t get_segment(IOMemoryDescriptor *md, uint64_t at, uint64_t *len, uint32_t) {
    for (auto &p : md->pieces) {
        if (at < p.len) {
            *len = p.len - at;
            return p.pa + at;
        }
        at -= p.len;
    }
    *len = 0;
    return 0;
}
static void *g_md_vtable[kpi::kSlotMdGetPhysicalSegment + 1];

extern "C" {
const uint64_t kpi_vtable_IOBlockStorageDevice[1024] = {};
const uint64_t kpi_vtable_OSMetaClass[256] = {};
const OSMetaClass kpi_gMetaClass_IOBlockStorageDevice = {};
uint8_t g_something[64], g_node[64], g_regs[64], g_flag[64];
static uint64_t g_reg_data[2];

void malum_darwin_iolog_tramp(const char *fmt, const uint64_t *a, size_t n) {
    uint64_t v[12] = {};
    for (size_t i = 0; i < n && i < 12u; ++i)
        v[i] = a[i];
    char line[512];
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wformat-nonliteral"
#pragma clang diagnostic ignored "-Wformat-security"
    std::snprintf(line, sizeof(line), fmt, v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[8], v[9], v[10],
                  v[11]);
#pragma clang diagnostic pop
    world::log += line;
    if (std::getenv("MT6893_TEST_LOG")) std::fputs(line, stdout);
}
void kpi_IODelay(unsigned us) {
    world::ufs->now += us;
}
void kpi_IOSleep(unsigned ms) {
    world::ufs->now += ms * 1000u;
    if (world::in_quiesce && world::thread == 1) { /* the collector gets the CPU */
        world::thread = 2;
        world::collector_round();
        world::thread = 1;
    }
}
void kpi_clock_get_uptime(uint64_t *t) {
    *t = ++world::ufs->now;
}
void kpi_absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns) {
    *ns = t * 1000u;
}
void kpi_nanoseconds_to_absolutetime(uint64_t ns, uint64_t *t) {
    *t = ns / 1000u;
}
void *kpi_IOMallocData(size_t n) {
    return std::malloc(n);
}
void kpi_IOFreeData(void *p, size_t) {
    std::free(p);
}
void kpi_bzero(void *p, size_t n) {
    std::memset(p, 0, n);
}
void *kpi_memcpy(void *d, const void *s, size_t n) {
    return std::memcpy(d, s, n);
}
IOLock *kpi_IOLockAlloc() {
    return new IOLock{false};
}
void kpi_IOLockLock(IOLock *l) {
    CHECK(!l->held);
    l->held = true;
}
void kpi_IOLockUnlock(IOLock *l) {
    CHECK(l->held);
    l->held = false;
}
void kpi_IOLockWakeup(IOLock *, void *, bool) {}
/* A caller sleeps: the collector gets the CPU. The collector itself must never end up here. */
int kpi_IOLockSleep(IOLock *l, void *, uint32_t) {
    if (world::thread == 2) {
        std::fprintf(stderr, "FAIL: the collector sleeps for something that only it can do\n");
        std::exit(1);
    }
    l->held = false;
    world::thread = 2;
    world::collector_round();
    world::thread = 1;
    l->held = true;
    return 0;
}
IOSimpleLock *kpi_IOSimpleLockAlloc() {
    return new IOSimpleLock{};
}
void kpi_IOSimpleLockLock(IOSimpleLock *) {}
void kpi_IOSimpleLockUnlock(IOSimpleLock *) {}
bool kpi_ml_set_interrupts_enabled(bool) {
    return true;
}
static uint64_t g_wake_at;
int kpi_assert_wait_deadline(void *, uint32_t, uint64_t deadline) {
    g_wake_at = deadline;
    return kThreadWaiting;
}
int kpi_thread_block(void (*)(void *, int)) {
    while (world::ufs->now < g_wake_at) {
        world::ufs->now += 20;
        world::ufs->step();
        if (world::handler && world::irq_works && world::ufs->irq()) {
            world::handler(nullptr, nullptr, nullptr, 0);
            CHECK(!world::ufs->irq()); /* a level interrupt that stays up would come again for ever */
            break;
        }
    }
    return 0;
}
int kpi_thread_wakeup_prim(void *, bool, int) {
    return 0;
}
void *kpi_current_thread() {
    return reinterpret_cast<void *>(static_cast<intptr_t>(world::thread));
}
void *kpi_IOCreateThread(IOThreadFunc, void *) {
    drv::g->collector = reinterpret_cast<void *>(2);
    drv::g->running = true;
    return g_something;
}
IOReturn kpi_IOService_registerInterrupt(IOService *, int, OSObject *, IOInterruptHandlerFn h, void *) {
    world::handler = h;
    return 0;
}
IOReturn kpi_IOService_enableInterrupt(IOService *, int) {
    return 0;
}
IOReturn kpi_IOService_disableInterrupt(IOService *, int) {
    return 0;
}
IOReturn kpi_IOService_unregisterInterrupt(IOService *, int) {
    return 0;
}
IORegistryEntry *kpi_IOBSDRegistryEntryForDeviceTree(const char *) {
    return reinterpret_cast<IORegistryEntry *>(g_node);
}
char *kpi_PE_boot_args() {
    return world::args.data();
}
int kpi_PE_parse_boot_argn(const char *name, void *out, int size) {
    int found = 0;
    std::istringstream words(world::args);
    for (std::string word; words >> word;) {
        const size_t equals = word.find('=');
        if (word.substr(0, equals) != name) continue;
        const std::string value = equals == std::string::npos ? "1" : word.substr(equals + 1u);
        char *end = nullptr;
        const int number = static_cast<int>(std::strtoll(value.c_str(), &end, 0));
        if (!value.empty() && *end == '\0')
            std::memcpy(out, &number, sizeof(number));
        else
            std::snprintf(static_cast<char *>(out), static_cast<size_t>(size), "%s", value.c_str());
        found = 1;
    }
    return found;
}
uintptr_t kpi_ml_io_map(uint64_t pa, uint64_t n) {
    return reinterpret_cast<uintptr_t>(world::ufs->at(pa, n));
}
uintptr_t kpi_ml_static_ptovirt(uint64_t pa) {
    return reinterpret_cast<uintptr_t>(&world::cpu.at(pa - world::ufs->ram_base));
}
IOBufferMemoryDescriptor *kpi_IOBufferMemoryDescriptor_withOptions(IOOptionBits options, size_t n,
                                                                   size_t align) {
    world::used = (world::used + align - 1u) & ~(align - 1u);
    if (world::used + n > world::cpu.size()) return nullptr;
    auto *p = &world::cpu[world::used];
    /* What the last user left in the caches: written back at any time from now on. */
    std::memset(p, 0xEE, n);
    if (world::combined && (options & kIOMapWriteCombineCache)) p = world::ufs->ram.get() + world::used;
    world::used += n;
    return reinterpret_cast<IOBufferMemoryDescriptor *>(p);
}
void *kpi_IOBufferMemoryDescriptor_getBytesNoCopy(IOBufferMemoryDescriptor *b) {
    return b;
}
IOReturn kpi_IOGeneralMemoryDescriptor_prepare(IOMemoryDescriptor *, IODirection) {
    return 0;
}
IOReturn kpi_IOGeneralMemoryDescriptor_complete(IOMemoryDescriptor *, IODirection) {
    return 0;
}
addr64_t kpi_IOGeneralMemoryDescriptor_getPhysicalSegment(IOMemoryDescriptor *m, IOByteCount, IOByteCount *n,
                                                          IOOptionBits) {
    auto *p = reinterpret_cast<uint8_t *>(m), *ram = world::ufs->ram.get();
    const bool direct = p >= ram && p < ram + ufsmodel::Model::kRamBytes;
    const auto at = static_cast<uint64_t>(p - (direct ? ram : world::cpu.data()));
    *n = world::cpu.size() - at;
    return world::ufs->ram_base + at;
}
const OSObject *kpi_OSMetaClassBase_metaCast(const OSObject *o, const char *name) {
    const auto *p = reinterpret_cast<const uint8_t *>(o);
    if (p == g_node || p == g_regs) return o;
    return reinterpret_cast<const IOMemoryDescriptor *>(o)->has_segments && std::strstr(name, "General")
               ? o
               : nullptr;
}
OSObject *kpi_IORegistryEntry_copyProperty(const void *, const char *key) {
    if (!std::strcmp(key, "malum-regs")) return reinterpret_cast<OSObject *>(g_regs);
    return world::generic ? reinterpret_cast<OSObject *>(g_flag) : nullptr;
}
const void *kpi_OSData_getBytesNoCopy(const OSObject *) {
    g_reg_data[0] = world::generic ? world::kUfs : 0x11270000ULL;
    g_reg_data[1] = world::generic ? 0x1000u : 0x2300u;
    return g_reg_data;
}
unsigned kpi_OSData_getLength(const OSObject *) {
    return 16;
}
void kpi_OSObject_release(const OSObject *) {}
const IORegistryPlane *kpi_IORegistryEntry_getPlane(const char *) {
    return reinterpret_cast<const IORegistryPlane *>(g_something);
}
IORegistryEntry *kpi_IORegistryEntry_fromPath(const char *path, const IORegistryPlane *, char *, int *,
                                              IORegistryEntry *) {
    return world::node && !std::strcmp(path, "/arm-io/mt6893-ufs")
               ? reinterpret_cast<IORegistryEntry *>(g_node)
               : nullptr;
}
IODirection kpi_IOMemoryDescriptor_getDirection(const IOMemoryDescriptor *m) {
    return m->direction;
}
IOByteCount kpi_IOMemoryDescriptor_getLength(const IOMemoryDescriptor *m) {
    return m->length();
}
IOByteCount kpi_IOMemoryDescriptor_readBytes(IOMemoryDescriptor *m, IOByteCount at, void *out,
                                             IOByteCount n) {
    for (uint64_t i = 0; i < n; ++i)
        static_cast<uint8_t *>(out)[i] = *m->byte(at + i);
    return n;
}
IOByteCount kpi_IOMemoryDescriptor_writeBytes(IOMemoryDescriptor *m, IOByteCount at, const void *in,
                                              IOByteCount n) {
    for (uint64_t i = 0; i < n; ++i)
        *m->byte(at + i) = static_cast<const uint8_t *>(in)[i];
    return n;
}
void *kpi_OSMetaClass_preModLoad(const char *) {
    return nullptr;
}
int kpi_OSMetaClass_postModLoad(void *) {
    return 0;
}
void kpi_OSMetaClass_ctor(OSMetaClass *, const char *, const OSMetaClass *, unsigned) {}
void kpi_OSMetaClass_instanceConstructed(const OSMetaClass *) {}
void kpi_IOBlockStorageDevice_ctor(void *, const OSMetaClass *) {}
bool kpi_IOBlockStorageDevice_init(void *, OSDictionary *) {
    return true;
}
void kpi_IORegistryEntry_setName(void *, const char *, const IORegistryPlane *) {}
bool kpi_IORegistryEntry_setPropStr(void *, const char *, const char *) {
    return true;
}
bool kpi_IORegistryEntry_setPropU64(void *, const char *, uint64_t, unsigned) {
    return true;
}
bool kpi_IORegistryEntry_setPropObj(void *, const char *, OSObject *) {
    return true;
}
OSObject *kpi_OSDictionary_withCapacity(unsigned) {
    return nullptr;
}
bool kpi_OSDictionary_setObject(OSObject *, const char *, const OSObject *) {
    return true;
}
OSObject *kpi_OSString_withCString(const char *) {
    return nullptr;
}
IOService *kpi_IOService_getResourceService() {
    return reinterpret_cast<IOService *>(g_something);
}
bool kpi_IOService_attach(IOService *, IOService *) {
    return true;
}
bool kpi_IOService_start(IOService *, IOService *) {
    return true;
}
void kpi_IOService_registerService(IOService *, IOOptionBits) {
    world::registered = true;
}
}

namespace {
#ifdef TEST_LINK_START
constexpr bool kStarts = true;
#else
constexpr bool kStarts = false;
#endif
#ifdef TEST_READ_ONLY
constexpr bool kReadOnly = true;
#else
constexpr bool kReadOnly = false;
#endif
#ifdef TEST_USERDATA /* ufs_gpt.hpp */
constexpr uint64_t kUnit = 31240192, kFirst = 1927168, kLast = 31230975;
std::vector<testgpt::Part> parts(const std::string &) {
    return testgpt::device_parts();
}
constexpr const char *kOtherPartition = "not userdata";
#else
constexpr uint64_t kUnit = 65536, kFirst = 4096, kLast = 36863;
std::vector<testgpt::Part> parts(const std::string &name) {
    return testgpt::ufs_parts(name);
}
constexpr const char *kOtherPartition = "not of our own type";
#endif
constexpr uint64_t kDisk = kLast - kFirst + 1;
const std::string kWrite = " malum_ufs_write=" + testgpt::kMacId,
                  kRead = " malum_ufs_read=" + testgpt::kMacId;

struct Rig {
    ufsmodel::Model m;
    explicit Rig(const std::string &name = "macOS") {
        world::ufs = &m;
        world::chip = nullptr;
        world::cpu.assign(ufsmodel::Model::kRamBytes, 0);
        world::clean = world::cpu;
        world::used = 0;
        world::top_mux = world::infra_gates = world::other_writes = 0;
        world::ref_clock = 3;
        world::link = 2;
        world::generic = world::node = world::irq_works = world::combined = true;
        world::registered = false;
        world::handler = nullptr;
        world::log.clear();
        world::thread = 1;
        world::collector_round = drv::collector_round;
        std::free(drv::g);
        drv::g = nullptr;
        drv::g_irq = {};
        m.running();
        m.lun[2].blocks = kUnit;
        m.dma = [this](uint64_t pa, void *p, uint32_t n,
                       bool to_device) { /* the controller sees memory, not the cache */
                                         uint8_t *d = m.ram.get() + (pa - m.ram_base);
                                         to_device ? std::memcpy(p, d, n) : std::memcpy(d, p, n);
        };
        put(0, testgpt::make_unit(kUnit, parts(name)));
        const auto n = testgpt::nested(kDisk);
        for (int i : {0, 1})
            if (name != "MALUM-SCRATCH" || kDisk == 32768) /* the device's has no name for it */
                m.lun[2].stable[kFirst + i].assign(n.begin() + i * 4096, n.begin() + (i + 1) * 4096);
    }
    void put(uint64_t, const testgpt::Unit &u) {
        for (size_t i = 0; i < 6; ++i)
            m.lun[2].stable[i].assign(&u.primary[i * 4096], &u.primary[i * 4096] + 4096);
        for (size_t i = 0; i < 64; ++i)
            m.lun[2].stable[kUnit - 64 + i].assign(&u.backup[i * 4096], &u.backup[i * 4096] + 4096);
    }
    bool start(const std::string &args) {
        world::args = "malum_ufs=1 -v" + args;
        const bool ok = drv::register_service();
        drv::root_device_resolved();
        CHECK(ok == world::registered);
        return ok;
    }
    void window() {
        m.may_first = kFirst;
        m.may_last = kLast;
    }
    void clean() {
        CHECK(m.stray == 0);
        if (m.bad) std::fprintf(stderr, "model: %s\n", m.complaint.c_str());
        CHECK(m.bad == 0 && world::other_writes == 0);
    }
};
bool logged(const std::string &text) {
    return world::log.find(text) != std::string::npos;
}

struct Result {
    int calls = 0;
    IOReturn status = 0;
    uint64_t bytes = 0u, when = 0u;
    std::function<void()> next;
};
void completed(void *target, void *, IOReturn status, uint64_t bytes) {
    auto *r = static_cast<Result *>(target);
    ++r->calls;
    r->status = status;
    r->bytes = bytes;
    r->when = world::ufs->now;
    CHECK(!drv::g->lock->held && world::thread == 2);
    if (r->next) r->next();
}
template <class R, class... A> R call(uint32_t slot, A... a) {
    return reinterpret_cast<R (*)(void *, A...)>(drv::g_vptr[slot])(nullptr, a...);
}
IOReturn request(IOMemoryDescriptor &m, uint64_t block, uint64_t count, Result &result, bool fua = false) {
    IOStorageCompletion completion{&result, completed, nullptr};
    IOStorageAttributes attributes{fua ? 1u : 0u, 0u, {}};
    m.vtable = g_md_vtable;
    return call<IOReturn>(kpi::kSlotBlkDoAsyncReadWrite, &m, block, count, &attributes, &completion);
}
void pump(Result &r) {
    world::thread = 2;
    for (int i = 0; i < 100000 && !r.calls; ++i)
        drv::collector_round();
    world::thread = 1;
}
IOReturn whole(IOMemoryDescriptor &m, uint64_t block, uint64_t count, bool fua = false) {
    Result r;
    const IOReturn now = request(m, block, count, r, fua);
    if (now != kIOReturnSuccess) {
        CHECK(r.calls == 0);
        return now;
    }
    pump(r);
    CHECK(r.calls == 1 && (r.status || r.bytes == m.length()));
    return r.status;
}
IOReturn flush() {
    return call<IOReturn>(kpi::kSlotBlkDoSynchronizeCache);
}

constexpr uint64_t kBuffers = 0x1C0000000ULL + 0x800000;
bool shows(Rig &r, const IOMemoryDescriptor &m, uint64_t lba) {
    std::vector<uint8_t> want(kBlock);
    for (uint64_t at = 0; at < m.length(); ++at) {
        if (at % kBlock == 0) r.m.read_block(r.m.lun[2], lba + at / kBlock, want.data());
        if (*m.byte(at) != want[at % kBlock]) return false;
    }
    return true;
}

[[maybe_unused]] void what_macos_sees() {
    const auto check = [](const std::string &args, uint64_t blocks, bool writable,
                          const char *text = nullptr) {
        Rig r;
        if (writable) r.window();
        const bool ok = r.start(args);
        CHECK(ok == (blocks != 0));
        if (text) CHECK(logged(text));
        if (ok) {
            uint64_t last = 0, size = 0;
            bool wp = false, cache = true;
            CHECK(call<IOReturn>(kpi::kSlotBlkReportMaxValidBlock, &last) == 0 && last == blocks - 1);
            CHECK(call<IOReturn>(kpi::kSlotBlkReportBlockSize, &size) == 0 && size == 4096);
            CHECK(call<IOReturn>(kpi::kSlotBlkReportWriteProtection, &wp) == 0 && wp == !writable);
            CHECK(call<IOReturn>(kpi::kSlotBlkGetWriteCacheState, &cache) == 0 && cache == writable);
            IOMemoryDescriptor in{nullptr, {{kBuffers, 8192}}, kIODirectionIn},
                out{nullptr, {{kBuffers, 8192}}, kIODirectionOut};
            const uint64_t offset = blocks == kUnit ? 0 : kFirst;
            CHECK(whole(in, 100, 2) == 0 && shows(r, in, offset + 100));
            CHECK(whole(in, blocks - 1, 2) == kIOReturnBadArgument &&
                  whole(in, 100, 1) == kIOReturnBadArgument);
            CHECK(whole(out, 100, 2) == (writable ? kIOReturnSuccess : kIOReturnNotWritable));
            const uint32_t flushes = r.m.flushes;
            CHECK(flush() == 0 && r.m.flushes == flushes + (writable ? 1 : 0) &&
                  (writable || r.m.writes == 0));
            CHECK(call<IOReturn>(kpi::kSlotBlkDoFormatMedia, uint64_t{0}) == kIOReturnUnsupported);
            CHECK(call<IOReturn>(kpi::kSlotBlkSetWriteCacheState, false) == kIOReturnUnsupported);
        } else {
            CHECK(r.m.writes == 0 && r.m.run == 0 && r.m.ie == 0);
        }
        r.clean();
    };
    check("", kUnit, false);
    check(" rd=md0", kUnit, false, "not the startup disk");
    check(kRead, kDisk, false, "read only");
    check(kWrite, kDisk, true, "WRITABLE");
    check(kWrite + kRead, 0, false, "not one partition GUID");
    check(" malum_ufs_write", 0, false, "not one partition GUID");
    check(" malum_ufs_write=" + testgpt::kDebianId, 0, false, kOtherPartition);
    check(" malum_ufs_write=0A1B2C3D-4E5F-6071-8293-A4B5C6D7E800", 0, false, "no partition has this GUID");
    check(" malum_ufs_irq=0" + kWrite, kDisk, true);
    {
        Rig r; /* without the boot-arg nothing is touched */
        const uint64_t before = r.m.now;
        world::args = "-v" + kWrite;
        CHECK(!drv::register_service() && r.m.now == before && !drv::g && drv::quiesce(0));
        world::node = false;
        world::args = "malum_ufs=1";
        CHECK(!drv::register_service() && r.m.commands == 0);
    }
    {
        Rig r;
        r.m.lun[2].protect = 1;
        CHECK(!r.start(kWrite) && logged("write protected"));
        r.clean();
    }
    {
        Rig r;
        r.m.lun[2].stable[kFirst + 1][0] ^= 1;
        CHECK(!r.start(kWrite) && logged("no nested disk"));
        r.clean();
    }
}

/* The MT6893: what Linux left decides whether anything is touched. */
void device() {
    const auto check = [](auto change, const char *text) {
        Rig r;
        world::generic = false;
        change();
        CHECK(r.start("") == !text && r.m.starts == 0);
        if (text) CHECK(logged(text) && r.m.commands == 0);
        r.clean();
    };
    check([] {}, nullptr);
    check([] { world::top_mux = 1u << 23; }, "the UFS clock is off");
    for (uint32_t bit : {28u, 13u, 11u})
        check([=] { world::infra_gates = 1u << bit; }, "a UFS clock gate is closed");
    check([] { world::ufs->hce = 0; }, "Linux has shut it down");
    check([] { world::ref_clock = 0; }, "reference clock is off");
    check([] { world::link = 3; }, "hibernating");
    check([] { world::link = 1; }, "not up");
    { /* no reset there: a fatal error ends the disk, and requests come back with an error */
        Rig r;
        world::generic = false;
        CHECK(r.start(""));
        r.m.fault = [](const uint8_t *) { return Fault::Fatal; };
        IOMemoryDescriptor in{nullptr, {{kBuffers, 4096}}, kIODirectionIn};
        CHECK(whole(in, 5, 1) == kIOReturnIOError && r.m.hce == 0 && whole(in, 5, 1) == kIOReturnIOError);
        CHECK(r.m.starts == 0);
    }
}

/* The same with everything around the controller, and allowed to start the link. */
struct ChipRig : Rig {
    ufsmodel::Chip chip{m};
    ChipRig() {
        world::generic = false;
        world::chip = &chip;
    }
    ~ChipRig() {
        world::chip = nullptr;
        world::without_linux = false;
    }
    bool reads(uint64_t block, uint64_t offset = 0) {
        IOMemoryDescriptor in{nullptr, {{kBuffers, 8192}}, kIODirectionIn};
        return whole(in, block, 2) == 0 && shows(*this, in, offset + block);
    }
};
const std::string kCold = " malum_ufs_cold=1";

/* The halt: requests under way still finish, the cache is stored, then nothing more. */
[[maybe_unused]] void quiesce() {
    const auto stop = [](uint32_t ms) {
        world::in_quiesce = true;
        const bool ok = drv::quiesce(ms);
        world::in_quiesce = false;
        return ok;
    };
    for (const bool write : {!kReadOnly, false})
        for (const char *irq : {"", " malum_ufs_irq=0"}) {
            Rig r;
            r.window();
            CHECK(r.start((write ? kWrite : std::string()) + irq));
            IOMemoryDescriptor md{nullptr, {{kBuffers, 8192}}, write ? kIODirectionOut : kIODirectionIn};
            Result open;
            CHECK(request(md, 100, 2, open) == 0);
            CHECK(stop(100) && open.calls == 1 && open.status == 0 && r.m.run == 0 && r.m.doorbell == 0);
            CHECK(r.m.lun[2].cache.empty() && r.m.flushes == (write ? 1u : 0u));
            const uint32_t before = r.m.commands;
            Result late;
            CHECK(request(md, 100, 2, late) == kIOReturnIOError && late.calls == 0 && r.m.commands == before);
            CHECK(stop(0) && r.m.commands == before);
            r.clean();
        }
    Rig r; /* a device that hangs costs only the time given */
    CHECK(r.start(""));
    r.m.fault = [](const uint8_t *) { return Fault::Drop; };
    IOMemoryDescriptor in{nullptr, {{kBuffers, 8192}}, kIODirectionIn};
    Result open;
    CHECK(request(in, 100, 2, open) == 0 && !stop(50) && open.calls == 0);
}

/* Whatever the caches still hold of the lists' memory must not come back over them. */
[[maybe_unused]] void old_lines() {
    for (const bool combined : {true, false})
        for (uint64_t seed = 1; seed <= 20; ++seed) {
            Rig r;
            world::combined = combined;
            world::evictions = seed << 32;
            CHECK(r.start("") && drv::g->lists.uncached_va != 0);
            IOMemoryDescriptor in{nullptr, {{kBuffers, 8192}}, kIODirectionIn};
            CHECK(whole(in, 77, 2) == 0 && shows(r, in, 77));
            world::evictions = 0;
            r.clean();
        }
}

/* Every state that Linux may leave without a usable link. */
const std::vector<std::function<void(ufsmodel::Chip &)>> kNoLink = {
    [](auto &c) { c.after_shutdown(); }, [](auto &c) { c.mux |= 1u << 23; },
    [](auto &c) { c.gates = 1u << 13; }, [](auto &c) { c.hibernating = true; },
    [](auto &c) { c.ref = 0; },          [](auto &c) { c.m.hce = 0, c.m.link = false; },
    [](auto &c) { c.m.link = false; },
};

[[maybe_unused]] void cold_start() {
    for (const auto &change : kNoLink) {
        ChipRig r;
        change(r.chip);
        CHECK(r.start(kCold) && r.m.starts == 1 && r.m.gear_changes == 1 && logged("gear 4/4, lanes 2/2"));
        CHECK(logged("as it was left (enable, status): ") && logged("resetting the device: 0x1 0x4") &&
              logged("with the link (enable, status): 0x1 0x10f") &&
              logged("  reference clock, link: 0x3 0x20000001") && !logged("failed start"));
        /* no deep stall, and the optional clock saving is as the reset left it */
        CHECK(r.reads(77) && r.reads(65534) && r.m.attr[0xD0A6] == 0 && r.m.attr[0xD0A1] == 0x20);
        CHECK(drv::g->core.refused == 0); /* it asks for nothing that is not on the list */
        r.clean();
        ChipRig q; /* not asked for */
        change(q.chip);
        CHECK(!q.start("") && q.m.starts == 0 && q.chip.changes == 0);
        q.clean();
    }
    { /* a link that can be used is kept */
        ChipRig r;
        CHECK(r.start(kCold) && r.m.starts == 0 && r.chip.changes == 0 && r.reads(5));
        r.clean();
    }
    { /* but not the bootloader's: its gear is not known */
        ChipRig r;
        world::without_linux = true;
        CHECK(r.start(kCold) && r.m.starts == 1 && r.m.gear_changes == 1 && logged("gear 4/4, lanes 2/2"));
        CHECK(logged("whatever the bootloader left") && r.reads(77) && r.reads(65534));
        r.clean();
        ChipRig q; /* and without leave to start a new one there is no disk */
        world::without_linux = true;
        CHECK(!q.start("") && q.m.starts == 0 && q.m.commands == 0 && q.chip.changes == 0 &&
              logged("the link has to start anew"));
        q.clean();
        ChipRig s; /* a link that the bootloader left hibernating or off */
        world::without_linux = true;
        s.chip.hibernating = true;
        CHECK(s.start(kCold) && s.m.starts == 1 && s.reads(5));
        s.clean();
    }
    for (int gear = 0; gear <= 5; ++gear) {
        ChipRig r;
        r.chip.after_shutdown();
        CHECK(r.start(kCold + " malum_ufs_gear=" + std::to_string(gear)) && r.reads(5));
        const uint32_t want = gear == 5 ? 0 : static_cast<uint32_t>(gear);
        CHECK(r.m.gear_changes == (want ? 1 : 0) && (!want || r.m.attr[0x1583] == want));
        r.clean();
    }
    for (uint32_t good : {3u, 2u, 1u, 0u}) { /* the highest gear does not work */
        ChipRig r;
        r.chip.after_shutdown();
        r.m.good_gear = good;
        CHECK(r.start(kCold) && r.reads(5) && r.m.starts == (good >= 2 ? 2u : good ? 3u : 4u));
        r.clean();
    }
    { /* an older UniPro version has no adapt */
        ChipRig r;
        r.chip.after_shutdown();
        r.m.version = 4;
        CHECK(r.start(kCold) && r.reads(5));
        r.clean();
    }
    { /* a change of gear that is refused leaves a slow link, which still answers */
        ChipRig r;
        r.chip.after_shutdown();
        r.m.agreed_gear = 2;
        CHECK(r.start(kCold) && r.reads(5) && r.m.starts == 2 && r.m.attr[0x1583] == 2);
        r.clean();
    }
    {
        ChipRig r;
        r.chip.after_shutdown();
        r.chip.forgets_ref = true;
        CHECK(r.start(kCold) && r.reads(5));
        r.clean();
    }
    for (const bool low : {true, false}) { /* the firmware does not reset the device: no start */
        ChipRig r;
        r.chip.after_shutdown();
        (low ? r.chip.refuses_reset_low : r.chip.refuses_reset_high) = true;
        CHECK(!r.start(kCold) && r.m.starts == 0 && r.m.commands == 0 && logged("firmware refused") &&
              logged("(operation, answer): 0x2 0xfffffffffffffffe") && !logged("with the link"));
        r.clean();
    }
    { /* the link needs a few tries */
        ChipRig r;
        r.chip.after_shutdown();
        r.m.bad_links = 3;
        CHECK(r.start(kCold) && r.m.starts == 4 && r.reads(5));
        r.clean();
    }
    /* fDeviceInit is set or read without an answer: asked again, but a third time without one, or 3 s, and it starts over */
    for (const auto &[opcode, times, starts] :
         {std::tuple<uint8_t, uint32_t, uint32_t>{6, 2, 1}, {6, 3, 2}, {5, 1, 1}, {5, 3, 2}}) {
        ChipRig r;
        r.chip.after_shutdown();
        uint32_t left = times;
        r.m.fault = [&, asked = opcode](const uint8_t *u) {
            return u[0] == 0x16 && u[12] == asked && left && left-- ? Fault::Drop : Fault::None;
        };
        CHECK(r.start(kCold) && r.reads(5) && r.m.starts == starts);
        r.clean();
    }
    { /* or never comes up */
        ChipRig r;
        r.chip.after_shutdown();
        r.m.no_link = true;
        CHECK(!r.start(kCold) && logged("link does not start") && r.m.starts == 4 && r.m.hce == 0 &&
              logged("  registers (enable, status): 0x1 ") &&
              logged("after the failed start (enable, status): 0 "));
        r.clean();
    }
    {
        ChipRig r;
        r.chip.after_shutdown();
        r.chip.no_ref = true;
        CHECK(!r.start(kCold) && r.m.starts == 0 && r.chip.ref_off_calls == 2); /* before and after */
        CHECK(!r.chip.pin && logged("does not wake up"));                       /* the device is left alone */
        r.clean();
    }
    { /* the clock does not start: nothing behind it is touched */
        ChipRig r;
        r.chip.after_shutdown();
        r.chip.gates_stuck = true;
        CHECK(!r.start(kCold) && r.m.starts == 0 && r.chip.calls == 0);
        r.clean();
    }
}

/* The link is lost, or the controller stops, while requests are open. */
[[maybe_unused]] void link_restart() {
    for (const bool taken_over : {true, false})
        for (const Fault f : {Fault::Fatal, Fault::LinkLost, Fault::PaInit}) {
            ChipRig r;
            if (!taken_over) r.chip.after_shutdown();
            r.window();
            CHECK(r.start(kWrite + kCold));
            const uint32_t before = r.m.starts;
            IOMemoryDescriptor out{nullptr, {{kBuffers + 0x10000, 8192}}, kIODirectionOut};
            std::memset(out.byte(0), 0x5A, 8192);
            CHECK(whole(out, 100, 2) == 0 && flush() == 0);
            /* Five writes at once; the first one meets the fault, and none of the others is answered. All were flushed
             * before, so nothing is lost, and the writes go on. */
            bool once = true;
            r.m.fault = [&](const uint8_t *u) {
                if (u[0] != 1 || u[16] != 0x2A || r.m.starts != before) return Fault::None;
                return std::exchange(once, false) ? f : Fault::Drop;
            };
            std::vector<IOMemoryDescriptor> d;
            for (uint64_t i = 0; i < 5; ++i)
                d.push_back({nullptr, {{kBuffers + 0x20000 + i * 8192, 8192}}, kIODirectionOut});
            Result done[5];
            for (uint64_t i = 0; i < 5; ++i) {
                std::memset(d[i].byte(0), static_cast<int>(i + 1), 8192);
                CHECK(request(d[i], 200 + 10 * i, 2, done[i]) == 0);
            }
            for (uint64_t i = 0; i < 5; ++i) {
                pump(done[i]);
                CHECK(done[i].calls == 1 && done[i].status == 0 && shows(r, d[i], kFirst + 200 + 10 * i));
            }
            CHECK(r.m.starts == before + 1 && drv::g->core.resets == 1 && !drv::g->core.writes_lost);
            CHECK(logged("the link was started again") && r.m.attr[0x1583] == 4 && flush() == 0);
            CHECK(r.reads(100, kFirst) && *out.byte(0) == 0x5A && r.reads(200, kFirst));
            /* Now with a write that was not flushed: it is gone, and macOS must hear of it. Reads go on. */
            CHECK(whole(out, 300, 2) == 0);
            once = true;
            r.m.fault = [&](const uint8_t *u) {
                return u[0] == 1 && u[16] == 0x28 && std::exchange(once, false) ? f : Fault::None;
            };
            CHECK(r.reads(100, kFirst) && drv::g->core.resets == 2 && drv::g->core.writes_lost);
            CHECK(flush() == kIOReturnIOError && whole(out, 300, 2) == kIOReturnIOError);
            r.clean();
        }
    { /* it does not come back: requests end with an error, and the controller is off */
        ChipRig r;
        CHECK(r.start(kCold));
        r.m.no_link = true;
        r.m.fault = [](const uint8_t *u) { return u[16] == 0x28 ? Fault::LinkLost : Fault::None; };
        IOMemoryDescriptor in{nullptr, {{kBuffers, 4096}}, kIODirectionIn};
        CHECK(whole(in, 5, 1) == kIOReturnIOError && whole(in, 5, 1) == kIOReturnIOError);
        CHECK(drv::g->core.dead && !drv::g->core.stuck && r.m.hce == 0);
        r.clean();
    }
    { /* without the boot-arg the link that Linux left is the only one */
        ChipRig r;
        CHECK(r.start(""));
        r.m.fault = [](const uint8_t *u) { return u[16] == 0x28 ? Fault::LinkLost : Fault::None; };
        IOMemoryDescriptor in{nullptr, {{kBuffers, 4096}}, kIODirectionIn};
        CHECK(whole(in, 5, 1) == kIOReturnIOError && r.m.starts == 0 && r.chip.changes == 0);
        r.clean();
    }
    for (uint64_t seed = 1; seed <= 6; ++seed) { /* again and again, with random requests */
        uint32_t resets = 0;
        ChipRig r;
        r.window();
        CHECK(r.start(kWrite + kCold));
        std::mt19937_64 rnd(seed);
        r.m.fault = [&](const uint8_t *u) {
            constexpr Fault all[] = {Fault::Fatal, Fault::LinkLost, Fault::PaInit, Fault::Drop, Fault::Busy};
            return u[0] == 1 && u[16] != 0 && rnd() % 40 == 0 ? all[rnd() % 5] : Fault::None;
        };
        for (int i = 0; i < 300; ++i) {
            const uint64_t blocks = rnd() % 32 + 1, at = 10 + rnd() % 500;
            const bool write = rnd() % 2;
            IOMemoryDescriptor md{
                nullptr, {{kBuffers + 0x4000, blocks * 4096}}, write ? kIODirectionOut : kIODirectionIn};
            if (write)
                for (uint64_t k = 0; k < md.length(); k += 97)
                    *md.byte(k) = static_cast<uint8_t>(rnd());
            CHECK(whole(md, at, blocks, true) == 0 && shows(r, md, kFirst + at));
            resets += std::exchange(drv::g->core.resets, 0); /* else it would give up after a few */
        }
        CHECK(resets > 3 && !drv::g->core.writes_lost);
        r.clean();
    }
}

/* The link fails for good during the speed test, which must end. */
[[maybe_unused]] void bench_ends() {
    ChipRig r;
    uint32_t reads = 0;
    r.m.fault = [&](const uint8_t *u) {
        return u[16] == 0x28 && ++reads > 20 ? Fault::LinkLost : Fault::None;
    };
    r.start(kCold + " malum_ufs_bench=16");
    CHECK(reads > 20 && drv::g->core.dead && logged("bench: ") && logged("FAILED"));
    r.clean();
}

/* A link that keeps failing: lower gears, then the end, so that the device is not reset for ever. */
[[maybe_unused]] void gives_up() {
    for (const int top : {4, 2, 0}) {
        ChipRig r;
        CHECK(r.start(kCold + " malum_ufs_gear=" + std::to_string(top)));
        IOMemoryDescriptor in{nullptr, {{kBuffers, 4096}}, kIODirectionIn};
        for (uint32_t n = 1; n <= 5; ++n) { /* each time one failure, and good reads between them */
            bool once = true;
            r.m.fault = [&](const uint8_t *u) {
                return u[16] == 0x28 && std::exchange(once, false) ? Fault::LinkLost : Fault::None;
            };
            const bool ok = whole(in, 5, 1) == 0;
            CHECK(ok == (n <= 4) && r.m.starts == std::min(n, 4u) && drv::g->core.dead == (n == 5));
            if (!ok) break;
            CHECK(r.reads(9));
            const uint32_t gear = static_cast<uint32_t>(top) >> (n / 2);
            CHECK(r.m.gear_changes == 0 || r.m.attr[0x1583] == (gear ? gear : 1));
            CHECK((r.m.attr[0x1571] == 0x11) == (gear != 0));
        }
        CHECK(logged("failed too often") && r.m.hce == 0 && whole(in, 5, 1) == kIOReturnIOError);
        CHECK(r.m.starts == 4);
        r.clean();
    }
    { /* gear 4 did not work at the start, so a restart does not try it again */
        ChipRig q;
        q.chip.after_shutdown();
        q.m.good_gear = 2;
        CHECK(q.start(kCold) && q.m.starts == 2);
        bool once = true;
        q.m.fault = [&](const uint8_t *u) {
            return u[16] == 0x28 && std::exchange(once, false) ? Fault::LinkLost : Fault::None;
        };
        CHECK(q.reads(5) && q.m.starts == 3 && q.m.attr[0x1583] == 2);
        q.clean();
    }
    ChipRig r; /* requests that fail every time: they end, and so does the link */
    CHECK(r.start(kCold));
    r.m.fault = [](const uint8_t *u) { return u[16] == 0x28 ? Fault::LinkLost : Fault::None; };
    IOMemoryDescriptor in{nullptr, {{kBuffers, 4096}}, kIODirectionIn};
    CHECK(whole(in, 5, 1) == kIOReturnIOError && r.m.starts <= 4);
    CHECK(whole(in, 5, 1) == kIOReturnIOError && drv::g->core.dead && r.m.starts == 4);
    r.clean();
}

/* malum_ufs_fault: one reset while requests are open, not before all that was written is stored. */
[[maybe_unused]] void reset_on_purpose() {
    for (const bool asked : {true, false}) {
        ChipRig r;
        r.window();
        CHECK(r.start(kWrite + kCold + (asked ? " malum_ufs_fault=2" : "")));
        const uint32_t before = r.m.starts;
        IOMemoryDescriptor out{nullptr, {{kBuffers + 0x10000, 8192}}, kIODirectionOut};
        std::memset(out.byte(0), 0x5A, 8192);
        CHECK(whole(out, 100, 2) == 0); /* in the drive's cache only */
        r.m.now += 3000000;
        const auto load = [&](int first) {
            std::vector<IOMemoryDescriptor> d;
            for (uint64_t i = 0; i < 6; ++i)
                d.push_back({nullptr,
                             {{kBuffers + 0x20000 + i * 8192, 8192}},
                             i % 2 ? kIODirectionOut : kIODirectionIn});
            Result done[6];
            for (uint64_t i = 0; i < 6; ++i) {
                if (i % 2) std::memset(d[i].byte(0), first + static_cast<int>(i), 8192);
                CHECK(request(d[i], i % 2 ? 200 + 10 * i : 100, 2, done[i]) == 0);
            }
            for (uint64_t i = 0; i < 6; ++i) {
                pump(done[i]);
                CHECK(done[i].calls == 1 && done[i].status == 0 &&
                      shows(r, d[i], kFirst + (i % 2 ? 200 + 10 * i : 100)));
            }
        };
        load(1);
        CHECK(drv::g->core.resets == 0 && r.m.starts == before &&
              logged("the next requests meet a reset") == asked);
        CHECK(flush() == 0);
        load(11);
        CHECK(drv::g->core.resets == (asked ? 1u : 0u) && r.m.starts == before + (asked ? 1u : 0u));
        CHECK(logged("A RESET ON PURPOSE") == asked && logged("the link was started again") == asked);
        CHECK(!drv::g->core.writes_lost && !drv::g->core.dead && flush() == 0 && r.reads(100, kFirst));
        r.m.now += 9000000;
        load(21); /* only once */
        CHECK(drv::g->core.resets == (asked ? 1u : 0u) && flush() == 0);
        r.clean();
    }
    ChipRig r; /* a link that cannot be started again is left alone */
    CHECK(r.start(" malum_ufs_fault=2"));
    r.m.now += 3000000;
    CHECK(r.reads(5) && r.reads(9) && logged("cannot be started again") && drv::g->core.resets == 0);
    r.clean();
}

/* What the link-start build has to do, with everything else open: reads go on, and nothing is ever written. */
[[maybe_unused]] void link_restart_reads() {
    uint32_t resets = 0;
    for (uint64_t seed = 1; seed <= 12; ++seed) {
        ChipRig r;
        if (seed % 2) r.chip.after_shutdown();
        CHECK(r.start((seed % 3 ? "" : kRead) + kCold));
        const uint64_t offset = seed % 3 ? 0 : kFirst;
        drv::g->core.policy.window.first = 0;
        drv::g->core.policy.window.last = kUnit - 1;
        drv::g->core.policy.window.open = true;
        std::mt19937_64 rnd(seed);
        r.m.fault = [&](const uint8_t *u) {
            constexpr Fault all[] = {Fault::Fatal, Fault::LinkLost, Fault::PaInit, Fault::Drop, Fault::Busy};
            return u[0] == 1 && u[16] != 0 && rnd() % 20 == 0 ? all[rnd() % 5] : Fault::None;
        };
        for (int i = 0; i < 200; ++i) {
            const uint64_t blocks = rnd() % 32 + 1, at = rnd() % 30000;
            const bool write = rnd() % 4 == 0;
            IOMemoryDescriptor md{
                nullptr, {{kBuffers + 0x4000, blocks * 4096}}, write ? kIODirectionOut : kIODirectionIn};
            CHECK((whole(md, at, blocks, rnd() % 2) == 0) == !write);
            if (!write) CHECK(shows(r, md, offset + at));
            if (rnd() % 20 == 0) CHECK(flush() == kIOReturnIOError);
            resets += std::exchange(drv::g->core.resets, 0); /* else it would give up after a few */
        }
        CHECK(!drv::g->core.policy.cold_start && !drv::g->core.dead);
        CHECK(r.m.writes == 0 && r.m.flushes == 0 && r.m.lun[2].cache.empty());
        r.clean();
    }
    CHECK(resets > 40);
}

/* The build for the device does nothing of this, whatever the boot-args say. */
[[maybe_unused]] void no_cold_start() {
    for (const auto &change : kNoLink) {
        ChipRig r;
        change(r.chip);
        CHECK(!r.start(kCold) && logged("does not start a link") && r.m.starts == 0 && r.chip.changes == 0);
        r.clean();
    }
    ChipRig r;
    CHECK(r.start(kCold) && r.reads(5));
    drv::g->core.host.restart = true; /* by some mistake */
    drv::g->core.policy.cold_start = true;
    r.m.fault = [](const uint8_t *u) { return u[16] == 0x28 ? Fault::LinkLost : Fault::None; };
    IOMemoryDescriptor in{nullptr, {{kBuffers, 4096}}, kIODirectionIn};
    CHECK(whole(in, 5, 1) == kIOReturnIOError && r.m.starts == 0 && r.chip.changes == 0 && !r.m.init_flag);
    r.clean();
}

/* Buffers of every shape. While the device works, the CPU changes the bytes around each piece, which may lie in the same
 * cache lines, and lines are written back and dropped at random. */
[[maybe_unused]] void buffers() {
    using P = std::vector<IOMemoryDescriptor::Piece>;
    std::vector<std::pair<P, bool>> shapes = {
        {{{kBuffers, 4096}}, false},
        {{{kBuffers, 0x40000 + 8192}}, false}, /* longer than one segment */
        {{{kBuffers, 1024 * 1024}}, false},
        {{{kBuffers + 64, 4096}}, false},
        {{{kBuffers + 0x4000, 0x4000}, {kBuffers + 0x20000, 0x4000}}, false},
        {{{kBuffers + 0x4000, 0x4000}, {kBuffers + 0x8000, 0x4000}}, false},
        {{{kBuffers + 0x4000, 64}, {kBuffers + 0x20000, 4096 - 64}}, false},
        {{{kBuffers + 8, 4096}}, true},
        {{{kBuffers + 0x4000, 100}, {kBuffers + 0x20000, 4096 - 100}},
         true}, /* ends in the middle of a line */
        {{{kBuffers + 0x4000, 4096}, {kBuffers + 0x20020, 4096}}, true},
        {{{kBuffers + 1, 1024 * 1024}}, true},
        {{}, true}, /* 256 pieces of 4096: more than the segment table holds */
    };
    for (uint64_t i = 0; i < 256; ++i)
        shapes.back().first.push_back({kBuffers + i * 8192, 4096});
    for (auto &[pieces, bounced] : shapes)
        for (bool segments : {true, false})
            for (bool write : {true, false}) {
                Rig r;
                r.window();
                CHECK(r.start(kWrite));
                IOMemoryDescriptor md{nullptr, pieces, write ? kIODirectionOut : kIODirectionIn, segments};
                const uint64_t blocks = md.length() / 4096;
                std::mt19937_64 rnd(7);
                std::vector<uint8_t> want(md.length());
                for (uint64_t i = 0; i < md.length(); ++i) {
                    *md.byte(i) = static_cast<uint8_t>(rnd());
                    want[i] = *md.byte(i);
                }
                std::map<uint64_t, uint8_t> around;
                const auto touch = [&] {
                    for (auto &p : md.pieces)
                        for (uint64_t n = 1; n <= 63; ++n)
                            for (uint64_t pa : {p.pa - n, p.pa + p.len + n - 1}) {
                                bool inside = false;
                                for (auto &q : md.pieces)
                                    inside = inside || (pa >= q.pa && pa < q.pa + q.len);
                                if (!inside)
                                    around[pa] = world::cpu[pa - r.m.ram_base] = static_cast<uint8_t>(rnd());
                            }
                };
                touch();
                Result result;
                CHECK(request(md, 200, blocks, result) == 0);
                touch();
                if (md.pieces.size() < 5) world::evict(3);
                pump(result);
                CHECK(result.calls == 1 && result.status == 0 &&
                      drv::g->bounced == (bounced || !segments ? 1u : 0u));
                CHECK(shows(r, md, kFirst + 200));
                if (write)
                    for (uint64_t i = 0; i < want.size(); ++i)
                        if (*md.byte(i) != want[i]) {
                            CHECK(!"a write changed its buffer");
                            break;
                        }
                bool intact = true;
                for (auto &[pa, v] : around)
                    intact = intact && world::cpu[pa - r.m.ram_base] == v;
                CHECK(intact);
                r.clean();
            }
    Rig r; /* memory that the device may not reach, and a request that is too large */
    CHECK(r.start(""));
    IOMemoryDescriptor large{nullptr, {{kBuffers, 1024 * 1024 + 4096}}, kIODirectionIn};
    CHECK(whole(large, 0, 257) == kIOReturnBadArgument);
}

/* Completions that start the next requests, with all slots taken: the collector must not wait for itself. */
[[maybe_unused]] void chains() {
    for (const char *irq : {"", " malum_ufs_irq=0"}) {
        Rig r;
        r.window();
        CHECK(r.start(kWrite + irq));
        r.m.latency = 300;
        int left = 600, finished = 0;
        std::vector<std::unique_ptr<Result>> results;
        std::vector<std::unique_ptr<IOMemoryDescriptor>> buffers;
        std::function<void()> next = [&] {
            for (int k = 0; k < 3 && left > 0; ++k) { /* more than one for each that ends */
                --left;
                const uint64_t n = static_cast<uint64_t>(left);
                buffers.push_back(std::make_unique<IOMemoryDescriptor>(
                    IOMemoryDescriptor{nullptr,
                                       {{kBuffers + n * 8192 + (n % 37 ? 0 : 8), 4096}},
                                       n % 2 ? kIODirectionIn : kIODirectionOut}));
                results.push_back(std::make_unique<Result>());
                results.back()->next = [&] {
                    ++finished;
                    next();
                };
                CHECK(request(*buffers.back(), 1000 + n * 2, 1, *results.back()) == 0);
            }
        };
        next();
        CHECK(flush() == 0);
        world::thread = 2;
        for (int i = 0; i < 100000 && finished < 600; ++i)
            drv::collector_round();
        CHECK(finished == 600);
        CHECK(r.m.max_depth == 31);
        for (size_t i = 0; i < results.size(); ++i)
            CHECK(results[i]->calls == 1 && results[i]->status == 0);
        world::thread = 1;
        r.clean();
    }
}

void interrupts() {
    Rig r;
    CHECK(r.start(""));
    IOMemoryDescriptor in{nullptr, {{kBuffers, 4096}}, kIODirectionIn};
    for (int i = 0; i < 20; ++i)
        CHECK(whole(in, 7, 1) == 0);
    CHECK(drv::g->interrupts && drv::g->missed == 0);
    world::irq_works = false; /* it never comes again: poll, and lose nothing */
    for (int i = 0; i < 20; ++i)
        CHECK(whole(in, 7, 1) == 0);
    CHECK(!drv::g->interrupts && logged("polling"));
    const uint64_t before = r.m.now;
    Result last;
    CHECK(request(in, 7, 1, last) == 0);
    pump(last);
    CHECK(last.calls == 1 && last.when - before < 2000);
    r.clean();
}

[[maybe_unused]] void write_test() {
    Rig r("MALUM-SCRATCH");
    r.window();
    CHECK(!r.start(kWrite + " malum_ufs_write_test=3") && logged("write test run 3 PASSED") &&
          logged("0 of 13 writes"));
    CHECK(r.m.writes > 5 && r.m.flushes > 5 && r.m.run == 0);
    r.clean();
    const auto media = r.m.lun[2];
    const auto again = [&](const std::string &args, const std::string &name, const char *text) {
        Rig q(name);
        if (name == "MALUM-SCRATCH") q.m.lun[2] = media;
        CHECK(!q.start(args) && logged(text) && q.m.writes == 0);
        q.clean();
    };
    again(kWrite + " malum_ufs_write_test=3", "MALUM-SCRATCH", "holds run 3 already");
    again(kWrite + " malum_ufs_write_test=3", "macOS", "no write test");
    again(kRead + " malum_ufs_write_test=3", "MALUM-SCRATCH", "no write test");
#ifdef TEST_USERDATA /* over ROCKNIX, but not over anything of macOS, damaged or too large as well */
    for (int kind = 0; kind < 6; ++kind) {
        Rig q("MALUM-SCRATCH");
        auto d = testgpt::nested(kind == 1 ? kDisk + 1016 : kDisk);
        if (kind == 2) d[4096 + 20] ^= 1;
        if (kind == 3) std::memcpy(&d[512], "EFI PART", 8), std::memset(&d[4096], 0, 4096);
        if (kind >= 4) std::memset(d.data(), 0, d.size());
        if (kind == 4) std::memcpy(&d[32], "NXSB", 4);
        if (kind == 5) d[510] = 0x55u, d[511] = 0xAAu, q.window();
        for (int i : {0, 1})
            q.m.lun[2].stable[kFirst + i].assign(d.begin() + i * 4096, d.begin() + (i + 1) * 4096);
        CHECK(!q.start(kWrite + " malum_ufs_write_test=3") &&
              logged(kind == 5 ? "run 3 PASSED" : "something of macOS is in it") &&
              (kind == 5) == (q.m.writes > 0));
        q.clean();
    }
#endif
    Rig q("MALUM-SCRATCH"); /* a device that says yes and stores something else */
    q.window();
    q.m.fault = [&](const uint8_t *u) {
        if (u[0] == 1 && u[16] == 0x35) q.m.lun[2].cache.clear();
        return Fault::None;
    };
    CHECK(!q.start(kWrite + " malum_ufs_write_test=4") && logged("DIFFERENT DATA") && logged("run 4 FAILED"));
}

void checks() {
    Rig r;
    CHECK(r.start(" malum_ufs_check=0:6,300:300," + std::to_string(kUnit - 1) + ":1 malum_ufs_bench=16"));
    std::vector<uint8_t> all(300 * 4096);
    for (uint64_t i = 0; i < 300; ++i)
        r.m.read_block(r.m.lun[2], 300 + i, &all[i * 4096]);
    char want[64];
    std::snprintf(want, sizeof(want), "check 300:300 read, CRC-32 %#010x",
                  testgpt::crc(all.data(), all.size()));
    CHECK(logged(want) && logged("check " + std::to_string(kUnit - 1) + ":1 read") &&
          logged("bench: 1024 KiB x 8: ok") && logged("4 KiB x 31: ok"));
    r.clean();
}

/* macOS writes the first and last block of its disk. With the driver's window opened by mistake, the fixed limits hold. */
[[maybe_unused]] void last_blocks() {
    Rig r;
    r.window();
    CHECK(r.start(kWrite) && logged("userdata build, writes only there"));
    IOMemoryDescriptor out{nullptr, {{kBuffers, 4096}}, kIODirectionOut};
    CHECK(whole(out, kDisk - 1, 1) == 0 && whole(out, 0, 1) == 0 && whole(out, kDisk, 1) != 0);
    CHECK(flush() == 0 && r.m.writes == 2);
    drv::g->core.policy.window.first = 0;
    drv::g->core.policy.window.last = kUnit - 1;
    drv::g->disk = {0, kUnit, true};
    for (uint64_t lba : {uint64_t{0}, kFirst - 1, kLast + 1, kLast + 1016, kLast + 1017, kUnit - 1})
        CHECK(whole(out, lba, 1) == kIOReturnIOError);
    CHECK(logged("A WRITE OUTSIDE USERDATA") && r.m.writes == 2);
    CHECK(whole(out, kFirst, 1) == 0 && whole(out, kLast, 1) == 0 && r.m.writes == 4);
    r.clean();
}

/* Random requests with faults, against a copy of what was written. */
[[maybe_unused]] void random_io(uint64_t seed) {
    Rig r;
    r.window();
    CHECK(r.start(kWrite));
    std::mt19937_64 rnd(seed);
    r.m.fault = [&](const uint8_t *u) {
        constexpr Fault all[] = {Fault::Drop, Fault::ControllerError, Fault::Busy, Fault::Attention,
                                 Fault::WrongTag};
        return u[0] == 1 && u[16] != 0 && rnd() % 40 == 0 ? all[rnd() % 5] : Fault::None;
    };
    for (int i = 0; i < 400; ++i) {
        const uint64_t blocks = rnd() % 32 + 1,
                       at = rnd() % 4 ? 10 + rnd() % 500 : kDisk - blocks - rnd() % 60;
        const uint64_t pa = kBuffers + (rnd() % 64) * 4096 + (rnd() % 3 ? 0 : rnd() % 4096);
        const bool write = rnd() % 2;
        IOMemoryDescriptor md{nullptr, {{pa, blocks * 4096}}, write ? kIODirectionOut : kIODirectionIn};
        if (write)
            for (uint64_t k = 0; k < md.length(); k += 97)
                *md.byte(k) = static_cast<uint8_t>(rnd());
        CHECK(whole(md, at, blocks, rnd() % 4 == 0) == 0);
        CHECK(shows(r, md, kFirst + at));
        if (rnd() % 10 == 0) CHECK(flush() == 0 && r.m.lun[2].cache.empty());
    }
    r.clean();
}
} // namespace

[[maybe_unused]] void read_only_build() {
    for (const std::string &args : {kWrite, kWrite + " malum_ufs_write_test=3"}) {
        Rig r("MALUM-SCRATCH");
        CHECK(!r.start(args) && logged("this build is read only") && r.m.writes == 0 && r.m.flushes == 0);
        r.clean();
    }
    for (const std::string &args : {std::string(), kRead}) {
        Rig r;
        CHECK(r.start(args) && logged(kStarts ? "link-start build, no data writes" : "read-only build"));
        const uint64_t offset = args.empty() ? 0 : kFirst;
        IOMemoryDescriptor in{nullptr, {{kBuffers, 8192}}, kIODirectionIn},
            out{nullptr, {{kBuffers, 8192}}, kIODirectionOut};
        CHECK(whole(in, 100, 2) == 0 && shows(r, in, offset + 100));
        CHECK(whole(out, 100, 2) == kIOReturnNotWritable && flush() == 0);
        bool wp = false;
        CHECK(call<IOReturn>(kpi::kSlotBlkReportWriteProtection, &wp) == 0 && wp);
        /* The window opened by some mistake: the guard still sends nothing. */
        drv::g->core.policy.window.first = 0;
        drv::g->core.policy.window.last = kUnit - 1;
        drv::g->core.policy.window.open = true;
        CHECK(whole(out, 100, 2) == kIOReturnIOError && flush() == kIOReturnIOError);
        CHECK(logged("NOT A READ") && r.m.writes == 0 && r.m.flushes == 0);
        CHECK(whole(in, 100, 2) == 0 && shows(r, in, offset + 100));
        r.clean();
    }
}

int main() {
    g_md_vtable[kpi::kSlotMdGetPhysicalSegment] = reinterpret_cast<void *>(get_segment);
#ifdef TEST_READ_ONLY
    read_only_build();
    device();
    old_lines();
    quiesce();
#ifdef TEST_LINK_START
    cold_start();
    gives_up();
    bench_ends();
    link_restart_reads();
#else
    no_cold_start();
#endif
    interrupts();
    checks();
    if (!g_failures) std::printf("mt6893_ufs_driver, %s build: ok\n", kStarts ? "link-start" : "read-only");
    return g_failures != 0;
#endif
    what_macos_sees();
    device();
    old_lines();
    quiesce();
    cold_start();
    gives_up();
    bench_ends();
    link_restart();
    reset_on_purpose();
    buffers();
    chains();
    interrupts();
    write_test();
    checks();
    for (uint64_t seed = 1; seed <= 5; ++seed)
        random_io(seed);
#ifdef TEST_USERDATA
    last_blocks();
#endif
    if (!g_failures) std::puts("mt6893_ufs_driver: ok");
    return g_failures != 0;
}
