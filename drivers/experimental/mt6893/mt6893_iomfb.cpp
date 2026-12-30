// SPDX-License-Identifier: MIT
/* The Retroid Pocket 4 Pro's display for WindowServer: an IOMobileFramebufferLegacy with one mode, 1334x750 at 60 Hz.
 *
 * The user client answers IOMobileFramebuffer.framework's external methods, the way the ROCK 5B port's rk3588_hdmi_iomfb.cpp
 * (pull request 57 of Project Malum) by Sven Guenther (0x6e3078, MIT) and Malum's drivers/bcm2712/display_bcm2712.cpp (cam396, MIT) do.
 * WindowServer draws the desktop and hands it over in SwapSubmit; the pointer comes in the same record as a layer of its
 * own. mt6893_display.cpp shows both. Sizes and places in Apple's classes and in the swap record are those of the kernel
 * that this is built for (kernel_layout.py). */

#include "display_frame_info.hpp"
#include "display_hotplug.hpp"
#include "display_modes.hpp"
#include "display_swap.hpp"
#include "mt6893_backlight.hpp"
#include "mt6893_display.hpp"
#include "mt6893_gpu_client.hpp"
#include "mt6893_hid.hpp"
#include "mt6893_registry.hpp"
#include "mt6893_screen_off.hpp"
#include "mt6893_unfreeze.hpp"
#include "v3d_service_class.hpp"

namespace malum::mt6893_iomfb {
namespace {

namespace disp = mt6893_display;
namespace hotplug = display::hotplug;
namespace modes = display::modes;
namespace frameinfo = display::frameinfo;
using disp::kHeight;
using disp::kWidth;

constexpr uint32_t kClientState = (kpi::kSizeIOUserClient + 15u) & ~15u; /* ours, behind Apple's object */
constexpr uint32_t kGammaBytes = 0xC0Cu;
constexpr uint32_t kPointsPerInch = 100u; /* see publish_attributes() */
/* WindowServer's sandbox lets it open clients whose class starts with this. */
constexpr char kClientName[] = "IOMobileFramebufferMt6893UserClient";
constexpr char kName[] = "MalumMt6893Framebuffer"; /* drivers/v3d71/metal/plugin/surfaces.inc looks for it */
constexpr disp::SwapLayout kSwapLayout{kpi::kSwapRecordBytes,   kpi::kSwapId,           kpi::kSwapSurfaces,
                                       kpi::kSwapSources,       kpi::kSwapDestinations, kpi::kSwapUpdates,
                                       kpi::kSwapDisabled,      kpi::kSwapDirty,        kpi::kSwapDirtyValid,
                                       kpi::kSwapHasBrightness, kpi::kSwapBrightness};

struct Client {
    task_t task;
    IOLock *lock;
    bool closed;
    int32_t pid; /* mt6893_unfreeze::opened() */
    display::SwapReceipts swaps;
    uint32_t surfaces[4];
};

v3d_svc::ServiceClass<kClientState + sizeof(Client)> g_clients{};
v3d_svc::ServiceClass<kpi::kSizeIOMobileFramebufferLegacy> g_framebuffer{};
CustomMetaClass g_clcd2{};
void (*g_client_base_dtor)(void *) = nullptr;

IOSurfaceRoot *g_surfaces = nullptr;
IOLock *g_notify_lock = nullptr;
hotplug::NotifyTable<void> *g_notify = nullptr; /* 2 KB: the kext has 8 KB of static data */
uint32_t g_display_id = 1u;
uint8_t *g_gamma = nullptr;
struct Counters {
    uint64_t swaps, desktops, whole, refused;
} g_count{};

Client *client(void *self) noexcept {
    return reinterpret_cast<Client *>(static_cast<uint8_t *>(self) + kClientState);
}

/* ---- swaps ---- */

IOSurfaceRoot *surface_root() noexcept {
    if (g_surfaces) return g_surfaces;
    OSDictionary *match = kpi_IOService_serviceMatching("IOSurfaceRoot", nullptr);
    if (!match) return nullptr;
    g_surfaces = reinterpret_cast<IOSurfaceRoot *>(kpi_IOService_copyMatchingService(match));
    kpi_OSObject_release(reinterpret_cast<const OSObject *>(match));
    return g_surfaces;
}

void release_surface(void *surface, void *mapping) noexcept {
    if (mapping) kpi_OSObject_release(static_cast<const OSObject *>(mapping));
    if (!surface) return;
    kpi_IOSurface_decrement_use_count(static_cast<IOSurface *>(surface));
    kpi_OSObject_release(static_cast<const OSObject *>(surface));
}

uint32_t memory_attribute(const void *at) noexcept;

/* malum_display_own_view=1: map uncached pictures cached, for when somebody else than the CPU draws them. Their lines are
 * dropped before we read (mt6893_display.cpp). XNU keeps one attribute for each page: this makes the clients' mappings cached,
 * too, seen in QEMU (0x44 before, 0xff after). So it is right only while no CPU writes into the picture: a line written there
 * would later go over what the GPU drew. */
IOMemoryMap *own_view(IOMemoryDescriptor *memory) noexcept {
    static int32_t wanted = -1;
    static uint32_t told = 0u;
    if (wanted < 0) wanted = mt6893_hid::number_arg("malum_display_own_view", 0) != 0;
    if (!wanted) return nullptr;
    const auto at = [](IOMemoryMap *m) {
        return m ? memory_attribute(reinterpret_cast<const void *>(kpi_IOMemoryMap_getVirtualAddress(m)))
                 : 0u;
    };
    IOMemoryMap *usual = told < 6u ? kpi_IOMemoryDescriptor_map(memory, 0u) : nullptr;
    const uint32_t before = at(usual);
    IOMemoryMap *own = kpi_IOMemoryDescriptor_map(memory, kIOMapCopybackCache);
    if (usual) {
        ++told;
        klog("[MT6893-DISP] own view: the usual one %#x before and %#x after, ours %#x\n", before, at(usual),
             at(own));
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(usual));
    }
    return own;
}

bool map_with(disp::Picture &p, bool ours) noexcept {
    IOMemoryDescriptor *memory = kpi_IOSurface_getMemoryDescriptor(static_cast<IOSurface *>(p.surface));
    IOMemoryMap *mapping = memory && ours ? own_view(memory) : nullptr;
    p.own_view = mapping != nullptr;
    if (!mapping && memory) mapping = kpi_IOMemoryDescriptor_map(memory, 0u);
    p.mapping = mapping;
    p.map = nullptr;
    if (!mapping) return false;
    p.image.pixels = reinterpret_cast<const uint8_t *>(kpi_IOMemoryMap_getVirtualAddress(mapping));
    return p.image.pixels && !(reinterpret_cast<uintptr_t>(p.image.pixels) % 8u);
}
/* For the pictures that the CPU has to turn. While the GPU does the others, nothing may make them cached: see own_view(). */
bool map_desktop(disp::Picture &p) noexcept {
    return map_with(p, !mt6893_gpu::can_turn());
}

/* The surface in use, until p.release(), and mapped unless it is a desktop. False: nothing is held. */
bool open_surface(task_t task, uint32_t id, disp::Picture &p, bool desktop = false) noexcept {
    IOSurfaceRoot *root = surface_root();
    IOSurface *surface = root ? kpi_IOSurfaceRoot_lookupSurface(root, id, task) : nullptr;
    if (!surface) return false;
    kpi_IOSurface_increment_use_count(surface);
    IOMemoryDescriptor *memory = kpi_IOSurface_getMemoryDescriptor(surface);
    p.release = release_surface;
    p.surface = surface;
    if (!memory || (!desktop && !map_with(p, false))) {
        release_surface(surface, p.mapping);
        return false;
    }
    if (desktop) p.map = map_desktop;
    p.image = {p.image.pixels, kpi_IOSurface_getWidth(surface), kpi_IOSurface_getHeight(surface),
               kpi_IOSurface_getBytesPerRow(surface), kpi_IOMemoryDescriptor_getLength(memory)};
    p.format = kpi_IOSurface_getPixelFormat(surface);
    return true;
}

/* How the CPU sees the memory at `at` (MAIR_EL1's byte): 0xff is cached, 0x44 is not and reads cost a hundred times more. */
uint32_t memory_attribute(const void *at) noexcept {
    (void)*static_cast<const volatile uint8_t *>(at); /* the page is mapped at the first access only */
    uint64_t par, daif;
    __asm__ volatile("mrs %1, daif\n msr daifset, #0xf\n at s1e1r, %2\n isb\n mrs %0, par_el1\n msr daif, %1"
                     : "=r"(par), "=&r"(daif)
                     : "r"(at));
    return par & 1u ? 0u : static_cast<uint32_t>(par >> 56);
}

bool whole_screen(disp::Rect r) noexcept {
    return !r.x && !r.y && r.width == static_cast<int32_t>(kWidth) &&
           r.height == static_cast<int32_t>(kHeight);
}

/* Holds the client's lock on entry and on return, but not while it waits for the display. */
IOReturn submit(void *self, const void *record, uint32_t bytes) noexcept {
    Client &c = *client(self);
    disp::Swap swap;
    if (!disp::Swap::read(record, bytes, kSwapLayout, swap)) return kIOReturnBadArgument;
    if (!c.swaps.claim(swap.id)) return kIOReturnNotReady;
    if (c.pid) mt6893_unfreeze::swapped();
    mt6893_backlight::set(swap.brightness);
    const disp::Shown told{swap.id, swap.requested, 0u, self};
    bool will_tell = false;

    if (swap.cursor.changed) {
        disp::Picture p;
        IOReturn moved = kIOReturnNotFound;
        if (swap.cursor.surface && open_surface(c.task, swap.cursor.surface, p)) {
            moved = p.format == 0x42475241u ? disp::move_cursor(p.image, swap.cursor, told)
                                            : kIOReturnUnsupported;
            release_surface(p.surface, p.mapping);
        }
        if (moved != kIOReturnSuccess) {
            if (swap.cursor.surface && g_count.refused++ < 8u)
                klog("[MT6893-DISP] cursor refused: surface %u, format %#x, %dx%d to %dx%d (%#x)\n",
                     swap.cursor.surface, p.format, swap.cursor.source.width, swap.cursor.source.height,
                     swap.cursor.destination.width, swap.cursor.destination.height,
                     static_cast<uint32_t>(moved));
            disp::hide_cursor(told);
        }
        will_tell = true;
        c.surfaces[1] = swap.cursor.surface;
    }
    if (swap.desktop.changed) c.surfaces[0] = swap.desktop.surface;
    ++g_count.swaps;
    if (!swap.desktop.changed || !swap.desktop.surface) {
        if (!will_tell) disp::nothing_new(told);
        c.swaps.complete(swap.id);
        return kIOReturnSuccess;
    }

    disp::Picture p;
    if (!open_surface(c.task, swap.desktop.surface, p, true)) return kIOReturnNotFound;
    p.source = swap.desktop.source;
    if (p.source.width <= 0 || p.source.height <= 0)
        p.source = {0, 0, static_cast<int32_t>(p.image.width), static_cast<int32_t>(p.image.height)};
    p.has_dirty = swap.has_dirty;
    p.dirty = swap.dirty;
    const bool first = g_count.desktops++ < 4u, known = disp::can_show(p),
               placed = whole_screen(swap.desktop.destination);
    if ((!known || !placed || first) && g_count.refused++ < 16u)
        klog("[MT6893-DISP] swap %u: surface %u, %ux%u, format %#x, row %u, from %d,%d %dx%d to %d,%d %dx%d, "
             "dirty %d: %d,%d %dx%d%s\n",
             swap.id, swap.desktop.surface, p.image.width, p.image.height, p.format, p.image.pitch,
             p.source.x, p.source.y, p.source.width, p.source.height, swap.desktop.destination.x,
             swap.desktop.destination.y, swap.desktop.destination.width, swap.desktop.destination.height,
             swap.has_dirty, swap.dirty.x, swap.dirty.y, swap.dirty.width, swap.dirty.height,
             known ? "" : ": REFUSED");
    if (!p.has_dirty) ++g_count.whole;
    const uint32_t id = swap.id;
    kpi_IOLockUnlock(c.lock);
    const IOReturn shown = disp::show(p, told); /* releases the surface */
    kpi_IOLockLock(c.lock);
    if (c.closed) return kIOReturnNotOpen;
    if (shown == kIOReturnSuccess) c.swaps.complete(id);
    return shown;
}

/* ---- notifications ---- */

/* QuartzCore sets the phase of its own display clock by these, and a program's drawables get their presentedTime from them. */
bool swap_shown(const disp::Shown &swap) noexcept {
    if (!g_notify->info_wanted(0u)) return false;
    bool told = false;
    kpi_IOLockLock(g_notify_lock);
    g_notify->for_frame_info(0u, swap.client, [&](hotplug::NotifyClient<void> &to) {
        uint64_t a[frameinfo::kMaxArgs];
        const uint32_t n =
            frameinfo::message(a, to.info.tags, swap.id, swap.time, to.info.last, swap.requested);
        if (swap.time > to.info.last) to.info.last = swap.time;
        told = kpi_IOUserClient_sendAsyncResult64WithOptions(to.info.ref, kIOReturnSuccess, a, n,
                                                             1u /* kIOUserNotifyOptionCanDrop */) ==
               kIOReturnSuccess;
    });
    kpi_IOLockUnlock(g_notify_lock);
    return told;
}

void forget_client(void *self) noexcept {
    void *ports[hotplug::kNotifyTypes]{};
    uint32_t n = 0u;
    kpi_IOLockLock(g_notify_lock);
    g_notify->remove(self, [&](void *port) {
        if (n < hotplug::kNotifyTypes) ports[n++] = port;
    });
    kpi_IOLockUnlock(g_notify_lock);
    for (uint32_t i = 0u; i < n; ++i)
        kpi_ipc_port_release_send(ports[i]);
}

IOReturn client_register_port(void *self, void *port, uint32_t type, uint32_t) noexcept {
    Client &c = *client(self);
    if (!c.lock) return kIOReturnNotOpen;
    void *old = nullptr;
    kpi_IOLockLock(c.lock);
    kpi_IOLockLock(g_notify_lock);
    const IOReturn rc =
        g_notify->register_port_if_open(c.closed, self, type, port, [&](void *p) { old = p; });
    kpi_IOLockUnlock(g_notify_lock);
    kpi_IOLockUnlock(c.lock);
    if (old) kpi_ipc_port_release_send(old);
    return rc;
}

/* ---- the user client ---- */

const OSMetaClass *client_meta(const void *) noexcept {
    return g_clients.type.as_meta();
}
const OSMetaClass *framebuffer_meta(const void *) noexcept {
    return g_framebuffer.type.as_meta();
}
OSObject *no_alloc(const OSMetaClass *) noexcept {
    return nullptr;
}
void never_freed(void *) noexcept {}

bool client_init(void *self, task_t task, void *security, uint32_t type, OSDictionary *properties) noexcept {
    if (!kpi_IOUserClient_initWithTask4(self, task, security, type, properties)) return false;
    Client &c = *client(self);
    c.task = task;
    c.lock = kpi_IOLockAlloc();
    if (c.lock) c.pid = mt6893_unfreeze::opened();
    return c.lock != nullptr;
}

IOReturn client_close(void *self) noexcept {
    Client &c = *client(self);
    if (c.lock) {
        kpi_IOLockLock(c.lock);
        if (!c.closed) mt6893_unfreeze::closed(c.pid);
        c.closed = true;
        c.swaps.cancel_all();
        kpi_IOLockUnlock(c.lock);
    }
    forget_client(self);
    disp::set_power(true);
    mt6893_screen_off::screen(true);
    (void)kpi_IOService_terminate(static_cast<IOService *>(self), 0u);
    return kIOReturnSuccess;
}

void client_destroy(void *self) noexcept {
    Client &c = *client(self);
    forget_client(self);
    if (c.lock) kpi_IOLockFree(c.lock);
    c.lock = nullptr;
    if (g_client_base_dtor) g_client_base_dtor(self);
}

void client_delete(void *self) noexcept {
    client_destroy(self);
    kpi_IOFreeData(self, kClientState + sizeof(Client));
}

/* Small wrappers around the argument block. A count or size that is too small is the caller's error. */
struct Arguments {
    IOExternalMethodArguments *a;

    bool in(uint32_t n) const noexcept { return a->scalarInput && a->scalarInputCount >= n; }
    uint64_t scalar(uint32_t n) const noexcept { return a->scalarInput[n]; }
    template <class... Values> IOReturn out(Values... values) const noexcept {
        const uint64_t all[] = {static_cast<uint64_t>(values)...};
        constexpr uint32_t n = sizeof...(Values);
        if (!a->scalarOutput || a->scalarOutputCount < n) return kIOReturnBadArgument;
        for (uint32_t i = 0u; i < n; ++i)
            a->scalarOutput[i] = all[i];
        a->scalarOutputCount = n;
        return kIOReturnSuccess;
    }
    /* Structure output, cleared; null if there is no room. */
    uint32_t *structure(uint32_t bytes) const noexcept {
        if (!a->structureOutput || a->structureOutputSize < bytes) return nullptr;
        mem_zero(a->structureOutput, bytes);
        a->structureOutputSize = bytes;
        return static_cast<uint32_t *>(a->structureOutput);
    }
};

/* Method numbers: IOMobileFramebufferUserClient's table, the same in 26B131 and 26C91 but for the swap record's size. */
IOReturn call(void *self, uint32_t method, const Arguments &x) noexcept {
    Client &c = *client(self);
    switch (method) {
    case 4u: { /* swap_start */
        if (c.swaps.open) return kIOReturnBusy;
        if (!x.a->scalarOutput || !x.a->scalarOutputCount) return kIOReturnBadArgument;
        return x.out(c.swaps.begin());
    }
    case 5u: /* swap_submit */
        return submit(self, x.a->structureInput, x.a->structureInputSize);
    case 6u: /* swap_wait */
        if (!x.in(2u)) return kIOReturnBadArgument;
        return c.swaps.ready(x.scalar(0u), x.scalar(1u)) ? kIOReturnSuccess : kIOReturnNotReady;
    case 7u: /* get_framebuffer_id */
        return x.out(g_display_id);
    case 8u: /* get_display_size */
        return x.out(kWidth, kHeight);
    case 12u: /* request_power_change */
        if (!x.in(1u)) return kIOReturnBadArgument;
        disp::set_power(x.scalar(0u) != 0u);
        mt6893_backlight::set_power(x.scalar(0u) != 0u);
        mt6893_screen_off::screen(x.scalar(0u) != 0u);
        return kIOReturnSuccess;
    case 17u: /* set_gamma_table: kept, not applied */
        if (!x.a->structureInput || x.a->structureInputSize != kGammaBytes) return kIOReturnBadArgument;
        mem_copy(g_gamma, x.a->structureInput, kGammaBytes);
        return kIOReturnSuccess;
    case 27u: /* get_gamma_table */
        if (uint32_t *out = x.structure(kGammaBytes)) {
            mem_copy(out, g_gamma, kGammaBytes);
            return kIOReturnSuccess;
        }
        return kIOReturnBadArgument;
    case 18u: /* is_main_display */
    case 25u: /* get_digital_out_state: connected */
        return x.out(1u);
    case 23u: /* set_digital_out_mode(colour, timing): there is one of each */
        if (!x.in(2u)) return kIOReturnBadArgument;
        return x.scalar(0u) == modes::kColorIdBase && x.scalar(1u) == modes::kTimingIdBase
                   ? kIOReturnSuccess
                   : kIOReturnUnsupported;
    case 24u: /* get_HDCP_downstream_state: none */
        return x.structure(0x10u) ? kIOReturnSuccess : kIOReturnBadArgument;
    case 28u: /* get_dot_pitch, 16.16 */
        return x.out(kPointsPerInch << 16);
    case 90u: /* get_dot_pitch_float */
        return x.out(__builtin_bit_cast(uint32_t, static_cast<float>(kPointsPerInch)));
    case 29u: /* get_display_area */
        if (uint32_t *out = x.structure(8u)) {
            out[0] = kWidth;
            out[1] = kHeight;
            return kIOReturnSuccess;
        }
        return kIOReturnBadArgument;
    case 42u: /* getExternalMirroringCapability: none */
        return x.structure(0x14u) ? kIOReturnSuccess : kIOReturnBadArgument;
    case 49u: /* surface_is_replaceable */
    case 57u: /* get_color_remap_mode */
    case 82u: /* get_protection_options */
        return x.out(0u);
    case 52u: /* swap_cancel */
        if (!x.in(1u)) return kIOReturnBadArgument;
        return c.swaps.claim(x.scalar(0u)) ? kIOReturnSuccess : kIOReturnNotReady;
    case 81u: /* swap_cancel_all */
        c.swaps.cancel_all();
        return kIOReturnSuccess;
    case 92u: /* swap_cancel_all_get_current */
        c.swaps.cancel_all();
        [[fallthrough]];
    case 91u: /* swap_get_current */
        return x.out(c.swaps.accepted);
    case 67u: /* splc_get_brightness: full. The backlight's level comes with the swaps */
        return x.out(0x10000u);
    case 72u: { /* set_notify(callback, context, type, tags) */
        if (!x.in(3u)) return kIOReturnBadArgument;
        kpi_IOLockLock(g_notify_lock);
        const IOReturn rc = g_notify->set_notify(
            self, x.scalar(0u), x.scalar(1u), static_cast<uint32_t>(x.scalar(2u)),
            [&](void *port, uint64_t callback, uint64_t context, uint64_t ref[8]) {
                kpi_IOUserClient_setAsyncReference64(ref, port, callback, context, c.task);
            });
        kpi_IOLockUnlock(g_notify_lock);
        return rc;
    }
    case 73u: /* set_tag_mask(type, mask) */
        if (!x.in(2u)) return kIOReturnBadArgument;
        if (x.scalar(0u) == hotplug::kNotifyFrameInfo) {
            kpi_IOLockLock(g_notify_lock);
            (void)g_notify->set_tags(self, static_cast<uint32_t>(x.scalar(1u)));
            kpi_IOLockUnlock(g_notify_lock);
        }
        return kIOReturnSuccess;
    case 74u: { /* supported_frame_info(tag) -> number of tags, flags; name */
        const uint64_t tag = x.in(1u) ? x.scalar(0u) : 0u;
        if (tag >= frameinfo::kTags) return kIOReturnBadArgument;
        if (uint32_t *name = x.structure(64u))
            mem_copy(name, frameinfo::kTagNames[tag], sizeof(frameinfo::kTagNames[0]));
        return x.out(frameinfo::kTags, 0u);
    }
    case 77u: { /* get_current_absolute_time */
        uint64_t now = 0u;
        kpi_clock_get_uptime(&now);
        return x.out(now);
    }
    case 79u: /* get_block. 0x41: the mode, as colour and timing */
        if (!x.in(1u) || x.scalar(0u) != 0x41u) return kIOReturnUnsupported;
        if (uint32_t *out = x.structure(8u)) {
            out[0] = modes::kColorIdBase;
            out[1] = modes::kTimingIdBase;
            return kIOReturnSuccess;
        }
        return kIOReturnBadArgument;
    case 83u: /* displayed_fb_surface */
        return x.in(1u) && x.scalar(0u) < 4u ? x.out(c.surfaces[x.scalar(0u)]) : kIOReturnBadArgument;
    /* Settings for hardware that is not here: brightness, dithering, colour, mirroring. WindowServer takes a refusal for
     * a broken display, so they are accepted, as in the other two drivers. */
    case 13u:
    case 14u:
    case 15u:
    case 20u:
    case 22u:
    case 30u:
    case 31u:
    case 33u:
    case 43u:
    case 44u:
    case 50u:
    case 51u:
    case 53u:
    case 55u:
    case 66u:
    case 68u:
    case 69u:
    case 78u:
    case 84u:
    case 87u:
    case 88u:
    case 89u:
        if (x.a->scalarOutput && x.a->scalarOutputCount) return x.out(0u);
        return kIOReturnSuccess;
    default:
        return kIOReturnUnsupported;
    }
}

IOReturn client_method(void *self, uint32_t method, IOExternalMethodArguments *a, IOExternalMethodDispatch *,
                       OSObject *, void *) noexcept {
    Client &c = *client(self);
    if (!a) return kIOReturnBadArgument;
    if (!c.lock) return kIOReturnNotOpen;
    kpi_IOLockLock(c.lock);
    const IOReturn rc = c.closed ? kIOReturnNotOpen : call(self, method, Arguments{a});
    kpi_IOLockUnlock(c.lock);
    return rc;
}

/* ---- the service ---- */

IOReturn new_client5(void *self, task_t task, void *security, uint32_t type, OSDictionary *properties,
                     IOUserClient **reply) noexcept {
    return g_clients.open(static_cast<IOService *>(self), reply, [&](IOService *made) {
        return client_init(made, task, security, type, properties);
    });
}
IOReturn new_client4(void *self, task_t task, void *security, uint32_t type, IOUserClient **reply) noexcept {
    return new_client5(self, task, security, type, nullptr, reply);
}
uint32_t display_width(const void *) noexcept {
    return kWidth;
}
uint32_t display_height(const void *) noexcept {
    return kHeight;
}
void display_size(const void *, uint32_t *w, uint32_t *h) noexcept {
    if (w) *w = kWidth;
    if (h) *h = kHeight;
}
uint32_t framebuffer_id(const void *) noexcept {
    return g_display_id;
}

/* A dictionary for setProperty. Every value is released here, the dictionary by whoever takes it. */
struct Dictionary {
    OSObject *d = kpi_OSDictionary_withCapacity(12u);

    Dictionary &object(const char *key, OSObject *value) noexcept {
        if (d && value) kpi_OSDictionary_setObject(d, key, value);
        if (value) kpi_OSObject_release(value);
        return *this;
    }
    Dictionary &number(const char *key, uint32_t value) noexcept {
        return object(key, kpi_OSNumber_withNumber(value, 32u));
    }
    Dictionary &text(const char *key, const char *value) noexcept {
        return object(key, kpi_OSString_withCString(value));
    }
    Dictionary &flag(const char *key, bool value) noexcept {
        return object(key, kpi_OSBoolean_withBoolean(value));
    }
};

void set_property(IOService *to, const char *key, OSObject *value) noexcept {
    if (!value) return;
    kpi_IORegistryEntry_setPropObj(to, key, value);
    kpi_OSObject_release(value);
}

OSObject *colour(uint32_t x, uint32_t y) noexcept {
    return Dictionary{}.number("X", x).number("Y", y).number("Gamma", 0x10000u).d;
}

OSObject *array_of(OSObject *only) noexcept {
    OSObject *array = kpi_OSArray_withCapacity(1u);
    if (array && only) kpi_OSArray_setObject(array, only);
    return array;
}

void publish_attributes(IOService *mfb) noexcept {
    /* The panel is 104 x 59 mm. macOS would take that for a Retina display and offer 667x375 points: too few for most
     * windows. So it is told the size at which 1334x750 points have an ordinary density. */
    constexpr uint32_t width_cm = kWidth * 254u / (kPointsPerInch * 100u),
                       height_cm = kHeight * 254u / (kPointsPerInch * 100u);
    set_property(mfb, "DisplayAttributes",
                 Dictionary{}
                     .object("ProductAttributes", Dictionary{}
                                                      .text("ManufacturerID", "MLM")
                                                      .number("ProductID", 0x6893u)
                                                      .number("SerialNumber", 1u)
                                                      .text("ProductName", "Retroid Pocket 4 Pro")
                                                      .number("WeekOfManufacture", 1u)
                                                      .number("YearOfManufacture", 2023u)
                                                      .d)
                     .object("Chromaticity", Dictionary{} /* sRGB, 16.16 */
                                                 .object("Red", colour(41943u, 21627u))
                                                 .object("Green", colour(19661u, 39322u))
                                                 .object("Blue", colour(9830u, 3932u))
                                                 .d)
                     .object("DefaultWhitePoint", colour(20493u, 21561u))
                     .flag("DefaultColorSpaceIsSRGB", true)
                     .flag("SupportsStandby", true)
                     .flag("SupportsPQEOTF", false)
                     .number("ContinuousFrequencySupport", 0u)
                     .number("MaxHorizontalImageSize", width_cm)
                     .number("MaxVerticalImageSize", height_cm)
                     .number("NativeFormatHorizontalPixels", kWidth)
                     .number("NativeFormatVerticalPixels", kHeight)
                     .number("PreciseAspectRatio", (kWidth << 16) / kHeight)
                     .d);
    set_property(mfb, "Transport", Dictionary{}.text("Upstream", "HDMI").text("Downstream", "HDMI").d);
    set_property(mfb, "IOMFBMaxSrcPixels",
                 Dictionary{}
                     .number("MaxSrcBufferWidth", 4096u)
                     .number("MaxSrcBufferHeight", 2560u)
                     .number("MaxSrcRectWidth", 4096u)
                     .number("MaxSrcRectTotal", 4096u * 2560u)
                     .number("IOMFBMaxCompressedSizeInBytes", 0u)
                     .d);
    set_property(mfb, "IOMFBScalingLimits",
                 Dictionary{}
                     .number("RGBLayer_MinScaleFraction", 1u)
                     .number("RGBLayer_MaxScale", 1u)
                     .number("YUVLayer_MinScaleFraction", 1u)
                     .number("YUVLayer_MaxScale", 1u)
                     .d);
    set_property(mfb, "IOMFBNumLayers",
                 Dictionary{}.number("FullFrameRequired", 0u).number("MaxNumLayers", 2u).d);
    kpi_IORegistryEntry_setPropU64(mfb, "CursorPlane", 1u,
                                   32u); /* QuartzCore: the pointer is layer 1 of a swap */
}

/* The one mode, as IOAVFamily's objects. IOMobileFramebuffer.framework reads them from the properties. */
bool publish_mode(IOService *mfb) noexcept {
    if (kpi_OSKextLoadKextWithIdentifier("com.apple.iokit.IOAVFamily") != 0) return false;
    const auto place = [](OSObject *element, uint64_t id, uint32_t score) {
        auto *raw = reinterpret_cast<uint8_t *>(element);
        *reinterpret_cast<uint64_t *>(raw + kpi::kAvElementIdOffset) = id;
        *reinterpret_cast<uint32_t *>(raw + kpi::kAvElementScoreOffset) = score;
    };
    OSObject *color = kpi_IOAVVideoColorElement_withCapabilities(2u, 8u, 0u, 0u, 0u, 10u, false, nullptr,
                                                                 nullptr, nullptr, nullptr);
    if (!color) return false;
    place(color, modes::kColorIdBase, modes::kColorIdBase);
    OSObject *colors = array_of(color);
    kpi_OSObject_release(color);

    modes::TimingEntry t{};
    t.timing_id = modes::kTimingIdBase;
    t.width = kWidth;
    t.height = kHeight;
    t.refresh_mhz = disp::kRefreshMilliHz;
    t.h_blank = 50u; /* the panel's 1384 lines and 901 pixels a line, turned */
    t.h_fp = 17u;
    t.h_sw = 4u;
    t.v_blank = 151u;
    t.v_fp = 74u;
    t.v_sw = 3u;
    t.pclk_hz = 74927000u;
    t.h_positive = t.v_positive = t.has_dtd = t.preferred = true;
    modes::AvTiming data{};
    modes::build_av_timing(t, data, modes::ScanInformation::Unknown);
    OSObject *timing = kpi_IOAVVideoTimingElement_withData(&data, 2u, 4u);
    if (timing) {
        place(timing, t.timing_id, 1000u);
        kpi_IOAVVideoTimingElement_setIsPreferred(timing, true);
        kpi_IOAVVideoTimingElement_setColorElements(timing, colors);
        set_property(mfb, "TimingElements", array_of(timing));
        set_property(mfb, "PreferredTimingElements", array_of(timing));
        kpi_OSObject_release(timing);
    }
    set_property(mfb, "ColorElements", colors);
    return timing != nullptr;
}

bool register_classes() noexcept {
    void *module = kpi_OSMetaClass_preModLoad("com.apple.driver.FairPlayIOKit");
    const bool ok =
        g_clients.type.init(kClientName, &kpi_gMetaClass_IOUserClient, kClientState + sizeof(Client),
                            no_alloc) &&
        g_clcd2.init("AppleCLCD2", &kpi_gMetaClass_IOMobileFramebufferLegacy,
                     kpi::kSizeIOMobileFramebufferLegacy, no_alloc) &&
        g_framebuffer.type.init(kName, g_clcd2.as_meta(), kpi::kSizeIOMobileFramebufferLegacy, no_alloc);
    if (module) kpi_OSMetaClass_postModLoad(module);
    return ok &&
           g_clients.prepare(kpi_vtable_IOUserClient, kpi::kVtableSlotsIOUserClient,
                             [](uint64_t *v) {
                                 g_client_base_dtor = reinterpret_cast<void (*)(void *)>(v[kpi::kSlotDtorD1]);
                                 set_vslot(v, kpi::kSlotDtorD1, client_destroy);
                                 set_vslot(v, kpi::kSlotDtorD0, client_delete);
                                 set_vslot(v, kpi::kSlotGetMetaClass, client_meta);
                                 set_vslot(v, kpi::kSlotUCInitWithTask4, client_init);
                                 set_vslot(v, kpi::kSlotUCClientClose, client_close);
                                 set_vslot(v, kpi::kSlotUCExternalMethod, client_method);
                                 set_vslot(v, kpi::kSlotUCRegisterNotificationPort, client_register_port);
                             }) &&
           g_framebuffer.prepare(kpi_vtable_IOMobileFramebufferLegacy,
                                 kpi::kVtableSlotsIOMobileFramebufferLegacy, [](uint64_t *v) {
                                     set_vslot(v, kpi::kSlotDtorD1, never_freed);
                                     set_vslot(v, kpi::kSlotDtorD0, never_freed);
                                     set_vslot(v, kpi::kSlotGetMetaClass, framebuffer_meta);
                                     set_vslot(v, kpi::kSlotNewUserClient5, new_client5);
                                     set_vslot(v, kpi::kSlotNewUserClient4, new_client4);
                                     set_vslot(v, kpi::kSlotMfbDisplayWidth, display_width);
                                     set_vslot(v, kpi::kSlotMfbDisplayHeight, display_height);
                                     set_vslot(v, kpi::kSlotMfbGetDisplaySize, display_size);
                                     set_vslot(v, kpi::kSlotMfbGetFramebufferId, framebuffer_id);
                                 });
}

} // namespace

/* QEMU only, malum_display_race: 1 takes the display's node out of the registry for a second, as macOS may still have
 * to connect it on the handheld; 2 does so without waiting for it below, which was the fault. */
int race_test(IOService *node) noexcept {
    int race = 0;
    if (!kpi_PE_parse_boot_argn("malum_display_race", &race, sizeof(race)) || race <= 0) return 0;
    OSObject *simulated = kpi_IORegistryEntry_copyProperty(node, "malum-simulated");
    if (!simulated) return 0;
    kpi_OSObject_release(simulated);
    static IOService *s_node, *s_parent;
    s_node = node;
    s_parent = reinterpret_cast<IOService *>(kpi_IORegistryEntry_copyParentEntry(node, kpi_gIOServicePlane));
    if (!s_parent) return 0;
    kpi_IOService_detach(s_node, s_parent);
    klog("[MT6893-DISP] race test %d: node taken out, connected %d\n", race, registry::connected(s_node));
    kpi_IOCreateThread(
        [](void *) {
            kpi_IOSleep(1000u);
            const bool back = kpi_IOService_attach(s_node, s_parent);
            klog("[MT6893-DISP] race test: node put back %d, connected %d\n", back,
                 registry::connected(s_node));
        },
        nullptr);
    return race;
}

bool register_service() noexcept {
    static bool tried = false;
    if (tried) return false;
    tried = true;
    if (kpi_OSKextLoadKextWithIdentifier("com.apple.iokit.IOMobileGraphicsFamily") != 0) {
        klog("[MT6893-DISP] off: no IOMobileGraphicsFamily\n");
        return false;
    }
    g_notify_lock = kpi_IOLockAlloc();
    g_gamma = static_cast<uint8_t *>(kpi_IOMallocData(kGammaBytes));
    g_notify = static_cast<hotplug::NotifyTable<void> *>(kpi_IOMallocData(sizeof(*g_notify)));
    if (!g_notify_lock || !g_gamma || !g_notify) return false;
    mem_zero(g_notify, sizeof(*g_notify));
    if (!disp::start(swap_shown) || !register_classes()) return false;
    mem_zero(g_gamma, kGammaBytes);

    IOService *mfb = g_framebuffer.create(kpi_IOMobileFramebufferLegacy_ctor);
    if (!mfb || !kpi_IOService_init(mfb, nullptr)) return false;
    kpi_IORegistryEntry_setName(mfb, kName, nullptr);
    kpi_IORegistryEntry_setPropStr(mfb, "IOName", "display0");
    kpi_IORegistryEntry_setPropStr(mfb, "IOClass", kName);
    kpi_IORegistryEntry_setPropStr(mfb, "IOUserClientClass", kClientName);
    kpi_IORegistryEntry_setPropStr(mfb, "IOMFBUUID", mt6893_backlight::kContainer);
    kpi_IORegistryEntry_setPropStr(mfb, "DisplayContainerID", mt6893_backlight::kContainer);
    kpi_IORegistryEntry_setPropBool(mfb, "external", true);
    kpi_IORegistryEntry_setPropBool(mfb, "dfr", false);
    kpi_IORegistryEntry_setPropBool(mfb, "AppleTV", false);
    kpi_IORegistryEntry_setPropBool(mfb, "NormalModeActive", true);
    kpi_IORegistryEntry_setPropBool(mfb, "IOMFBRGBMultiPlaneSupportKey", false);
    const struct {
        const char *key;
        uint32_t value;
    } numbers[] = {{"primary", 0u},
                   {"DisplayWidth", kWidth},
                   {"DisplayHeight", kHeight},
                   {"canvas-width", kWidth},
                   {"canvas-height", kHeight},
                   {"DPTimingModeId", modes::kTimingIdBase},
                   {"DPColorModeId", modes::kColorIdBase},
                   {"DisplayCount", 1u}};
    for (const auto &n : numbers)
        kpi_IORegistryEntry_setPropU64(mfb, n.key, n.value, 32u);
    auto *raw = reinterpret_cast<uint8_t *>(mfb);
    *reinterpret_cast<uint32_t *>(raw + kpi::kMfbWidthOffset) = kWidth;
    *reinterpret_cast<uint32_t *>(raw + kpi::kMfbHeightOffset) = kHeight;
    publish_attributes(mfb);
    if (!publish_mode(mfb)) klog("[MT6893-DISP] IOAVFamily made no mode\n");

    const bool no_wait = race_test(disp::provider()) == 2;
    IOService *provider = no_wait ? disp::provider() : registry::provider_for(disp::provider(), "display");
    if (!kpi_IOService_attach(mfb, provider)) return false;
    if (!kpi_IOService_start(mfb, provider)) {
        kpi_IOService_detach(mfb, provider);
        return false;
    }
    const auto id = static_cast<uint32_t>(kpi_IORegistryEntry_getRegistryEntryID(mfb));
    g_display_id = id ? id : 1u;
    kpi_IORegistryEntry_setPropU64(mfb, "DisplayID", g_display_id, 32u);
    const bool found = registry::connected(mfb);
    kpi_IOService_registerService(mfb, 0u);
    if (found)
        klog("[MT6893-DISP] framebuffer service online, display %u\n", g_display_id);
    else
        klog("[MT6893-DISP] THE FRAMEBUFFER SERVICE IS NOT IN THE REGISTRY: WindowServer will not find the "
             "display\n");
    disp::start_check();
    return true;
}

} // namespace malum::mt6893_iomfb
