// SPDX-License-Identifier: MIT
/* The accelerator service that WindowServer looks for before it draws anything. Metal loads the plug-in that is named
 * in its properties (MalumCpuMetal, drivers/experimental/mali-g77/metal/build_cpu_metal.py), which draws on the CPU into IOSurfaces. So there
 * is no GPU work here at all: this only says who we are, and that finished pictures come through SwapSubmit
 * (mt6893_iomfb.cpp) and not from the plug-in. It is what remains when the Mali-G77's driver is
 * off or does not start (mt6893_gpu_client.cpp).
 *
 * The service, its user client and the way they are published are after Malum's drivers/v3d71/malum_v3d_service.cpp
 * (cam396, MIT) and the ROCK 5B port's rk3588_gpu_sw.cpp (pull request 57 of Project Malum) by Sven Guenther
 * (0x6e3078, MIT). */

#include "mt6893_hid.hpp"
#include "v3d_jobs.h"
#include "v3d_service_class.hpp"
#include "vma2_kpi.hpp"

/* WindowServer asks for screen pictures in write-combined memory, for a GPU that writes them. Here the CPU draws them and
 * mt6893_display.cpp compares them, and a CPU read from such memory takes over 100 ns each: 133 ms for a whole picture on
 * the device. So with this renderer they get normal, cached memory. The panel never reads them: it has its own buffer.
 * IOSurface::parse_properties jumps here where it stores IOSurfaceCacheMode (w9, IOMemoryDescriptor's kIOMap bits; the
 * surface is x19). Only x16 and x17 may change, and no flags. */
extern "C" {
__attribute__((used, visibility("hidden"))) uint32_t g_mt6893_cpu_draws = 0u;
__attribute__((naked, used)) void mt6893_iosurface_cache_mode() {
    __asm__("adrp x16, g_mt6893_cpu_draws\n"
            "ldr w16, [x16, :lo12:g_mt6893_cpu_draws]\n"
            "cbz w16, 1f\n"
            "sub w17, w9, #0x400\n" /* kIOMapWriteCombineCache */
            "cbnz w17, 1f\n"
            "mov w9, wzr\n" /* the memory's default */
            "1: str w9, [x19, #156]\n"
            "b kpi_IOSurface_cache_mode_stored\n");
}
}

namespace malum::mt6893_accel {
namespace {

constexpr uint32_t kNodeBytes = kpi::kSizeIOService, kClientBytes = kpi::kSizeIOUserClient;
constexpr uint32_t kServiceBytes =
    kpi::kSizeIOGPU > kpi::kSizeIOAccelerator ? kpi::kSizeIOGPU : kpi::kSizeIOAccelerator;
constexpr char kPlugin[] = "MalumCpuMetal";
constexpr char kClientName[] = "IOAccelMt6893UserClient"; /* sandboxes allow clients by the prefix IOAccel */

v3d_svc::ServiceClass<kNodeBytes> g_node{};
v3d_svc::ServiceClass<kServiceBytes> g_service{};
v3d_svc::ServiceClass<kClientBytes> g_clients{};
v3d_svc::Publication g_live{};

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
void (*g_client_base_dtor)(void *) = nullptr;

void client_delete(void *self) noexcept {
    if (g_client_base_dtor) g_client_base_dtor(self);
    kpi_IOFreeData(self, kClientBytes);
}

IOReturn client_close(void *self) noexcept {
    (void)kpi_IOService_terminate(static_cast<IOService *>(self), 0u);
    return kIOReturnSuccess;
}

IOReturn client_method(void *, uint32_t method, IOExternalMethodArguments *a, IOExternalMethodDispatch *,
                       OSObject *, void *) noexcept {
    if (!a) return kIOReturnBadArgument;
    switch (method) {
    case MALUM_GPU_INFO:
        if (!a->structureOutput || a->structureOutputSize < sizeof(MalumGpuInfo)) return kIOReturnBadArgument;
        mem_zero(a->structureOutput, sizeof(MalumGpuInfo)); /* no cores, no revision: there is no GPU */
        static_cast<MalumGpuInfo *>(a->structureOutput)->board_rev = 0x6893u;
        a->structureOutputSize = sizeof(MalumGpuInfo);
        return kIOReturnSuccess;
    case MALUM_QUERY_QUEUE:
        if (!a->scalarOutput || a->scalarOutputCount < MALUM_QUEUE_WORDS) return kIOReturnBadArgument;
        for (uint32_t i = 0u; i < MALUM_QUEUE_WORDS; ++i)
            a->scalarOutput[i] = 0u;
        a->scalarOutputCount = MALUM_QUEUE_WORDS;
        return kIOReturnSuccess;
    case MALUM_ENABLE_DISPLAY_SWAPS: /* version 2 -> 2: SwapSubmit names the surface to show */
        if (!a->scalarInput || a->scalarInputCount != 1u || !a->scalarOutput || a->scalarOutputCount < 1u)
            return kIOReturnBadArgument;
        if (a->scalarInput[0] != 2u) return kIOReturnUnsupported;
        a->scalarOutput[0] = 2u;
        a->scalarOutputCount = 1u;
        return kIOReturnSuccess;
    default:
        return kIOReturnUnsupported;
    }
}

IOReturn new_client5(void *self, task_t task, void *security, uint32_t type, OSDictionary *properties,
                     IOUserClient **reply) noexcept {
    if (!task || type != 0u) return kIOReturnBadArgument;
    return g_clients.open(static_cast<IOService *>(self), reply, [&](IOService *made) {
        return kpi_IOUserClient_initWithTask4(made, task, security, type, properties);
    });
}
IOReturn new_client4(void *self, task_t task, void *security, uint32_t type, IOUserClient **reply) noexcept {
    return new_client5(self, task, security, type, nullptr, reply);
}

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
    if (kpi_OSKextLoadKextWithIdentifier("com.apple.iokit.IOGPUFamily") != 0) {
        klog("[MT6893-ACCEL] off: no IOGPUFamily\n");
        return nullptr;
    }
    void *module = kpi_OSMetaClass_preModLoad("com.apple.driver.FairPlayIOKit");
    const bool ok =
        g_node.type.init("MalumMt6893SGXNode", &kpi_gMetaClass_IOService, kNodeBytes, no_alloc) &&
        g_clients.type.init(kClientName, &kpi_gMetaClass_IOUserClient, kClientBytes, no_alloc) &&
        g_service.type.init("MalumMt6893Accelerator", &kpi_gMetaClass_IOGPU, kServiceBytes, no_alloc);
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
                               set_vslot(v, kpi::kSlotDtorD0, client_delete);
                               set_vslot(v, kpi::kSlotGetMetaClass, client_meta);
                               set_vslot(v, kpi::kSlotUCClientClose, client_close);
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
    /* The node "sgx" is where Apple's tools look for the number of GPU cores. */
    kpi_IORegistryEntry_setName(node, "sgx", nullptr);
    kpi_IORegistryEntry_setPropStr(node, "device_type", "sgx");
    kpi_IORegistryEntry_setPropU64(node, "gpu-core-count", 0u, 32u);

    kpi_IORegistryEntry_setName(service, "MalumMt6893Accelerator", nullptr);
    const struct {
        const char *key, *value;
    } texts[] = {{"IOClass", "MalumMt6893Accelerator"},
                 {"IOMatchCategory", "IOAccelerator"},
                 {"IOUserClientClass", kClientName},
                 {"MetalPluginName", kPlugin},
                 {"MetalPluginClassName", "MalumV3DMTLDevice"},
                 {"model", "Software Metal (CPU)"}};
    for (const auto &t : texts)
        kpi_IORegistryEntry_setPropStr(service, t.key, t.value);
    kpi_IORegistryEntry_setPropU64(service, "IOAccelRevision", 2u, 32u);
    kpi_IORegistryEntry_setPropU64(service, "IOAcceleratorTypes", 1u, 32u);
    kpi_IORegistryEntry_setPropU64(service, "GPUCoreCount", 0u, 32u);
    kpi_IORegistryEntry_setPropU64(service, "gpu-core-count", 0u, 32u);

    IOService *parent = publish_under(node, resources) ? node : resources;
    if (!publish_under(service, parent)) return nullptr;
    klog("[MT6893-ACCEL] online: %s.bundle draws on the CPU\n", kPlugin);
    return service;
}

} // namespace

bool register_service() noexcept {
    if (!g_live.install(publish)) return false;
    if (mt6893_hid::number_arg("malum_cached_pictures", 1) != 0)
        __atomic_store_n(&g_mt6893_cpu_draws, 1u, __ATOMIC_RELEASE);
    return true;
}

} // namespace malum::mt6893_accel
