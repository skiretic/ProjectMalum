// SPDX-License-Identifier: MIT
/* Opens and closes a user client of ours in a small kernel of its own, which does with classes what XNU does: a class may be made
 * only between preModLoad() and postModLoad(), the latter turns its name from plain text into a symbol, and whoever opens a client
 * asks it for that name, as the sandbox does. A class made outside panicked the device at the first open. */
#include "osmetaclass_lock.cpp"

#include "mt6893_gl_surface.cpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>

#define CHECK(x)                                                                                             \
    do {                                                                                                     \
        if (!(x)) std::printf("FAIL line %d: %s\n", __LINE__, #x), std::exit(1);                             \
    } while (0)

struct malum::OSMetaClass {
    uint64_t words[8];
};
using namespace malum;

namespace {

struct Name {
    std::string text;
    bool symbol, loading; /* made between preModLoad() and postModLoad() */
};
std::map<const void *, Name> g_classes;
std::map<void *, int> g_objects; /* user clients and who holds them */
std::map<void *, size_t> g_memory;
int g_module, g_lock_word, g_locked, g_freed;
bool g_loading, g_no_module, g_no_start;

uint64_t method_of(const void *object, uint32_t slot) {
    const uint64_t *table;
    std::memcpy(&table, object, sizeof(table));
    return table[slot];
}
void base_dtor(void *) {
    ++g_freed;
}
void drop(void *object) {
    CHECK(g_objects.at(object) > 0);
    if (--g_objects[object]) return;
    g_objects.erase(object);
    reinterpret_cast<void (*)(void *)>(method_of(object, kpi::kSlotDtorD0))(object);
}

} // namespace

extern "C" {
extern const uint64_t kpi_vtable_IOUserClient[kpi::kVtableSlotsIOUserClient + 2u] = {
    0u, 0u, reinterpret_cast<uint64_t>(base_dtor), reinterpret_cast<uint64_t>(base_dtor)};
extern const uint64_t kpi_vtable_OSMetaClass[kpi::kVtableSlotsOSMetaClass + 2u] = {};
extern const OSMetaClass kpi_gMetaClass_IOUserClient = {};
IORecursiveLock *kpi_OSKext_sKextLock = reinterpret_cast<IORecursiveLock *>(&g_lock_word);

void *kpi_IOMallocData(size_t n) {
    void *p = std::malloc(n);
    g_memory[p] = n;
    return p;
}
void kpi_IOFreeData(void *p, size_t n) {
    CHECK(g_memory.at(p) == n);
    g_memory.erase(p);
    std::free(p);
}
void kpi_bzero(void *p, size_t n) {
    std::memset(p, 0, n);
}
IOLock *kpi_IOLockAlloc(void) {
    return reinterpret_cast<IOLock *>(&g_lock_word);
}
void kpi_IOLockLock(IOLock *) {}
void kpi_IOLockUnlock(IOLock *) {}
void kpi_IORecursiveLockLock(IORecursiveLock *) {
    ++g_locked;
}
void kpi_IORecursiveLockUnlock(IORecursiveLock *) {
    CHECK(g_locked-- > 0);
}

void *kpi_OSMetaClass_preModLoad_raw(const char *) {
    CHECK(!g_loading && g_locked == 1);
    if (g_no_module) return nullptr;
    g_loading = true;
    return &g_module;
}
int kpi_OSMetaClass_postModLoad_raw(void *module) {
    CHECK(g_loading && module == &g_module);
    g_loading = false;
    for (auto &c : g_classes)
        if (c.second.loading) c.second.symbol = true, c.second.loading = false;
    return 0;
}
void kpi_OSMetaClass_ctor(OSMetaClass *self, const char *name, const OSMetaClass *, unsigned int) {
    g_classes[self] = {name, false, g_loading};
}
void kpi_OSMetaClass_instanceConstructed(const OSMetaClass *self) {
    CHECK(g_classes.count(self));
}
void kpi_IOUserClient_ctor(void *self, const OSMetaClass *) {
    g_objects[self] = 1;
}
bool kpi_IOUserClient_initWithTask4(void *, task_t, void *, uint32_t, OSDictionary *) {
    return true;
}
bool kpi_IOService_attach(IOService *self, IOService *) {
    return ++g_objects.at(self);
}
void kpi_IOService_detach(IOService *self, IOService *) {
    drop(self);
}
bool kpi_IOService_start(IOService *, IOService *) {
    return !g_no_start;
}
bool kpi_IOService_terminate(IOService *self, IOOptionBits) {
    drop(self); /* no longer attached */
    return true;
}
void kpi_OSObject_release(const OSObject *self) {
    drop(const_cast<OSObject *>(self));
}
int32_t kpi_proc_selfpid(void) {
    return 1;
}
void *kpi_proc_find(int32_t) {
    return &g_module;
}
int32_t kpi_proc_rele(void *) {
    return 0;
}
task_t kpi_proc_task(void *process) {
    return static_cast<task_t>(process);
}
OSDictionary *kpi_IOService_serviceMatching(const char *, OSDictionary *) {
    return nullptr;
}
IOService *kpi_IOService_copyMatchingService(OSDictionary *) {
    return nullptr;
}
IOSurface *kpi_IOSurfaceRoot_lookupSurface(IOSurfaceRoot *, uint32_t, task_t) {
    return nullptr;
}
IOReturn kpi_IOSurfaceRoot_copyPortNameForSurfaceInTask(IOSurfaceRoot *, task_t, IOSurface *, uint32_t *) {
    return kIOReturnError;
}
}

namespace {

/* open(reply) opens one; use(client) calls it. */
template <class Open, class Use> void open_and_close(const char *name, Open open, Use use) {
    const size_t before = g_memory.size();
    for (int round = 0; round < 3; ++round) {
        IOUserClient *client = nullptr;
        g_no_start = round == 1; /* a client that does not start goes away, too */
        const IOReturn result = open(&client);
        if (g_no_start) {
            CHECK(result != kIOReturnSuccess && !client);
        } else {
            CHECK(result == kIOReturnSuccess && client);
            const auto *type = reinterpret_cast<const OSMetaClass *(*)(const void *)>(
                method_of(client, kpi::kSlotGetMetaClass))(client);
            const Name &n = g_classes.at(type);
            CHECK(n.text == name);
            CHECK(n.symbol); /* else: the panic */
            use(client);
            CHECK(reinterpret_cast<IOReturn (*)(void *)>(method_of(client, kpi::kSlotUCClientClose))(
                      client) == kIOReturnSuccess);
            drop(client); /* IOKit's own reference */
        }
        CHECK(g_objects.empty() && g_memory.size() == before && g_freed == round + 1);
    }
    CHECK(!g_loading && !g_locked);
}
[[maybe_unused]] IOReturn call(IOUserClient *client, uint32_t selector, IOExternalMethodArguments &args) {
    return reinterpret_cast<IOReturn (*)(void *, uint32_t, IOExternalMethodArguments *,
                                         IOExternalMethodDispatch *, OSObject *, void *)>(
        method_of(client, kpi::kSlotUCExternalMethod))(client, selector, &args, nullptr, nullptr, nullptr);
}

} // namespace

int main() {
    auto *service = reinterpret_cast<IOService *>(&g_module);
    auto *task = reinterpret_cast<task_t>(&g_module);
    g_no_module = true; /* no class at all then, and OpenGL stays with the CPU */
    CHECK(!mt6893_gl::surface_client_ready() && g_classes.empty() && !g_locked);
    g_no_module = false;
    CHECK(mt6893_gl::surface_client_ready());
    open_and_close(
        "MalumG77GLSurface",
        [&](IOUserClient **reply) {
            return mt6893_gl::open_surface_client(service, task, nullptr, mt6893_gl::kClientType, nullptr,
                                                  reply);
        },
        [](IOUserClient *client) {
            const uint64_t in[2] = {5u, 4u};
            IOExternalMethodArguments args{};
            args.scalarInput = in, args.scalarInputCount = 2u;
            CHECK(call(client, 7u, args) == kIOReturnSuccess); /* a surface */
        });
    std::puts("mt6893 client classes: PASS");
}
