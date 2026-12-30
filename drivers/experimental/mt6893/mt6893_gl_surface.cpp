/* Copied from MordorMinion's port to the RK3588 (github.com/MordorMinion/ProjectMalum, 2270dbcf,
 * malum-kext/accel_surface.cpp), with other names. SPDX-License-Identifier: MIT. See THIRD_PARTY_NOTICES.md. */
/* The surface client of the accelerator service: how OpenGL's pictures get to SkyLight, which shows them in the window
 * (mt6893_gl_surface.hpp). The calls up to kSetShapeLength are IOAccelSurfaceConnect.h's, and SkyLight makes them through IOKit's
 * IOAccelCreateSurface and its kin; the last two are for the plug-in (gl_drawable.inc). A client reaches only surfaces of its own task, and
 * puts only pictures there that the task has. */

#include "mt6893_gl_surface.hpp"
#include "mt6893_gl_client.hpp"
#include "malum_platform.hpp"
#include "v3d_service_class.hpp"

extern "C" malum::task_t kpi_proc_task(void *proc); /* build_mt6893_kext.py */

namespace malum::mt6893_gl {

namespace {

enum : uint32_t {
    kSetIdMode = 7u,
    kSetScale = 8u,
    kSetShape = 9u,
    kFlush = 10u,
    kControl = 16u,
    kSetShapeLength = 17u,
    kGetShape = 100u,   /* out: width, height, mode */
    kPutPicture = 101u, /* in: place, the IOSurface's number, 0 for none */
};
constexpr uint64_t kControlPicture = 20u; /* of kControl: a port for the picture at a place */
constexpr uint32_t kClientSize = 0x200u;
struct Region { /* IOAccelDeviceRegion without its rectangles */
    uint32_t rectangles;
    int16_t x, y, width, height;
};

v3d_svc::ServiceClass<kClientSize> g_class{};
void (*g_base_dtor)(void *) = nullptr;
IOLock *g_lock = nullptr;
SurfaceTable<IOSurface *> *g_surfaces = nullptr;

void release(IOSurface *surface) noexcept {
    kpi_OSObject_release(reinterpret_cast<const OSObject *>(surface));
}
const OSMetaClass *meta(const void *) noexcept {
    return g_class.type.as_meta();
}
OSObject *no_alloc(const OSMetaClass *) noexcept {
    return nullptr;
}
void leave(const void *self) noexcept {
    const platform::ScopedIoLock lock(g_lock);
    g_surfaces->leave(self, release);
}
void dtor0(void *self) noexcept {
    leave(self);
    if (g_base_dtor) g_base_dtor(self);
    kpi_IOFreeData(self, kClientSize);
}
IOReturn close(void *self) noexcept {
    leave(self);
    kpi_IOService_terminate(static_cast<IOService *>(self), 0u);
    return kIOReturnSuccess;
}
/* The task that calls. Its process is there as long as it does. */
task_t caller() noexcept {
    void *process = kpi_proc_find(kpi_proc_selfpid());
    const task_t task = process ? kpi_proc_task(process) : nullptr;
    if (process) (void)kpi_proc_rele(process);
    return task;
}
IOSurfaceRoot *root() noexcept {
    static IOSurfaceRoot *found = nullptr; /* two callers at once find the same one */
    if (found) return found;
    OSDictionary *match = kpi_IOService_serviceMatching("IOSurfaceRoot", nullptr);
    if (!match) return nullptr;
    found = reinterpret_cast<IOSurfaceRoot *>(kpi_IOService_copyMatchingService(match));
    kpi_OSObject_release(reinterpret_cast<const OSObject *>(match));
    return found;
}

IOReturn set_shape(const void *self, const IOExternalMethodArguments &args) noexcept {
    Region region{};
    if (!args.structureInput || args.structureInputSize < sizeof(region)) return kIOReturnBadArgument;
    mem_copy(&region, args.structureInput, sizeof(region));
    const platform::ScopedIoLock lock(g_lock);
    return g_surfaces->resize(self, region.width, region.height) ? kIOReturnSuccess : kIOReturnBadArgument;
}
IOReturn picture_port(const void *self, uint64_t place, uint64_t &port) noexcept {
    IOSurfaceRoot *const surfaces = root();
    const platform::ScopedIoLock lock(g_lock);
    IOSurface *const picture = g_surfaces->picture(self, place);
    if (!surfaces || !picture) return kIOReturnNotFound;
    uint32_t name = 0u;
    const IOReturn result =
        kpi_IOSurfaceRoot_copyPortNameForSurfaceInTask(surfaces, caller(), picture, &name);
    port = name;
    return result;
}
IOReturn put_picture(const void *self, uint64_t place, uint64_t number) noexcept {
    IOSurfaceRoot *const surfaces = root();
    if (!surfaces || place >= kPictures || number > 0xffffffffu) return kIOReturnBadArgument;
    IOSurface *picture = nullptr;
    if (number != 0u) {
        picture = kpi_IOSurfaceRoot_lookupSurface(surfaces, static_cast<uint32_t>(number), caller());
        if (!picture) return kIOReturnNotFound;
    }
    const platform::ScopedIoLock lock(g_lock);
    if (g_surfaces->put(self, static_cast<uint32_t>(place), picture, release)) return kIOReturnSuccess;
    if (picture) release(picture);
    return kIOReturnNotFound;
}

IOReturn method(void *self, uint32_t selector, IOExternalMethodArguments *arguments,
                IOExternalMethodDispatch *, OSObject *, void *) noexcept {
    if (!arguments) return kIOReturnBadArgument;
    IOExternalMethodArguments &args = *arguments;
    const auto scalars = [&](uint32_t in, uint32_t out) {
        return args.scalarInputCount >= in && args.scalarOutputCount >= out &&
               (in == 0u || args.scalarInput) && (out == 0u || args.scalarOutput);
    };
    switch (selector) {
    case kSetIdMode: {
        const task_t task = caller();
        if (!task || !scalars(2u, 0u)) return kIOReturnBadArgument;
        const platform::ScopedIoLock lock(g_lock);
        return g_surfaces->join(self, task, static_cast<uint32_t>(args.scalarInput[0]),
                                static_cast<uint32_t>(args.scalarInput[1]), release)
                   ? kIOReturnSuccess
                   : kIOReturnNoMemory;
    }
    case kSetShape:
    case kSetShapeLength:
        return set_shape(self, args);
    case kSetScale: /* the driver is told of a size of its own by OpenGL */
    case kFlush:
        return kIOReturnSuccess;
    case kControl:
        if (!scalars(2u, 1u)) return kIOReturnBadArgument;
        return args.scalarInput[0] == kControlPicture
                   ? picture_port(self, args.scalarInput[1], args.scalarOutput[0])
                   : kIOReturnUnsupported;
    case kGetShape: {
        SurfaceShape shape{};
        if (!scalars(0u, 3u)) return kIOReturnBadArgument;
        const platform::ScopedIoLock lock(g_lock);
        if (!g_surfaces->shape(self, shape)) return kIOReturnNotFound;
        args.scalarOutput[0] = shape.width;
        args.scalarOutput[1] = shape.height;
        args.scalarOutput[2] = shape.mode;
        return kIOReturnSuccess;
    }
    case kPutPicture:
        return scalars(2u, 0u) ? put_picture(self, args.scalarInput[0], args.scalarInput[1])
                               : kIOReturnBadArgument;
    default:
        return kIOReturnUnsupported;
    }
}

} // namespace

bool surface_client_ready() noexcept {
    /* Between these two only: postModLoad() makes the class's name a symbol. Outside it stays plain text, and the kernel jumps into that text
     * when somebody asks an open client for its class's name. */
    void *module = kpi_OSMetaClass_preModLoad("com.apple.driver.FairPlayIOKit");
    if (!module) return false;
    const bool named =
        g_class.type.init("MalumG77GLSurface", &kpi_gMetaClass_IOUserClient, kClientSize, no_alloc);
    if (kpi_OSMetaClass_postModLoad(module) != 0 || !named) return false;
    g_lock = kpi_IOLockAlloc();
    g_surfaces = static_cast<SurfaceTable<IOSurface *> *>(kpi_IOMallocData(sizeof(*g_surfaces)));
    if (!g_lock || !g_surfaces) return false;
    mem_zero(g_surfaces, sizeof(*g_surfaces)); /* an empty table */
    return g_class.prepare(kpi_vtable_IOUserClient, kpi::kVtableSlotsIOUserClient, [](uint64_t *m) {
        g_base_dtor = reinterpret_cast<void (*)(void *)>(m[kpi::kSlotDtorD1]);
        set_vslot(m, kpi::kSlotDtorD0, dtor0);
        set_vslot(m, kpi::kSlotGetMetaClass, meta);
        set_vslot(m, kpi::kSlotUCClientClose, close);
        set_vslot(m, kpi::kSlotUCExternalMethod, method);
    });
}
IOReturn open_surface_client(IOService *service, task_t task, void *security, uint32_t type,
                             OSDictionary *properties, IOUserClient **handler) noexcept {
    return g_class.open(service, handler, [&](IOService *client) {
        return kpi_IOUserClient_initWithTask4(client, task, security, type, properties);
    });
}

} // namespace malum::mt6893_gl
