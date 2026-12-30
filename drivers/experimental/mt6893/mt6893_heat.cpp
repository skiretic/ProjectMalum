// SPDX-License-Identifier: MIT
/* Tells macOS how hot the Retroid Pocket 4 Pro is, so that programs can do less (ProcessInfo.thermalState).
 *
 * On a Mac Apple's AppleSMCSensorDispatcher reads the key mTPL from the SMC once a second, and thermalmonitord takes it from there. The
 * dispatcher starts on the device tree node "smc-tempsensor", which boot/pack.py adds together with the boot-arg, and waits for the
 * resource AppleSMCEmbeddedResource, an object of a class below AppleSMC. This is that object, and all that it can do is to answer that one key.
 *
 * It is never registered as a service. So nobody who looks for an SMC finds one, no more than without this file: not powerd, systemstats
 * or powerexperienced, which would read and write keys about battery, fan and sleep, and not Apple's drivers for an SMC's chargers.
 * Nothing can be written. The Raspberry Pi's counterpart (smc_pi5.cpp) is a whole SMC with a fan; the way to the heat warning is from Pectin's
 * a51b16f4 (github.com/Cosmo/pectin) by Cosmo, MIT: licenses/pectin.txt.
 *
 * Boot-arg: malum_heat_warning=1. */

#include "mt6893_heat.hpp"

#include "malum_platform.hpp"
#include "mt6893_heat_policy.hpp"
#include "mt6893_hid.hpp"
#include "vma2_kpi.hpp"

namespace malum::mt6893_heat {
namespace {

constexpr char kResource[] = "AppleSMCEmbeddedResource";
constexpr char kNode[] = "/arm-io/smc-tempsensor";
constexpr uint32_t kHeatKey = 0x6D54504Cu; /* 'mTPL' */
constexpr uint32_t kKeyNotFound = 0x84u;   /* an SMC's answer */
/* AppleSMC::smcReadKeyWithSMC(key, unit, room, value). build_mt6893_kext.py checks that the dispatcher calls it there. */
constexpr uint32_t kSlotReadKey = 277u;
constexpr uint32_t kLeastBytes = 0x300u, kMostBytes = 0x2000u;

struct State {
    CustomMetaClass meta;
    Heat heat;
    uint32_t taken; /* atomic: only one reader at a time moves `heat` on */
};
State *g;

OSObject *no_factory(const OSMetaClass *) noexcept {
    return nullptr;
}
void keep(void *) noexcept {}
const OSMetaClass *meta_class(const void *) noexcept {
    return g->meta.as_meta();
}
IOReturn unsupported(void *) noexcept {
    return kIOReturnUnsupported;
}

/* On the dispatcher's work loop. */
uint32_t read_key(void *, uint32_t key, uint8_t, uint64_t room, void *value) noexcept {
    if (key != kHeatKey || !value || room < sizeof(uint32_t)) return kKeyNotFound;
    if (__atomic_exchange_n(&g->taken, 1u, __ATOMIC_ACQUIRE) == 0u) {
        const mt6893_safety::Reading r = mt6893_safety::last_reading();
        const Level before = g->heat.level(), now = g->heat.step(r);
        if (now != before)
            klog("[MT6893-HEAT] macOS is told %s: chip %d, GPU %d %d, board %d\n",
                 now == Level::Serious ? "serious"
                 : now == Level::Fair  ? "fair"
                                       : "nominal",
                 r.soc_mc, r.gpu_mc[0], r.gpu_mc[1], r.board_mc);
        __atomic_store_n(&g->taken, 0u, __ATOMIC_RELEASE);
    }
    const auto level = static_cast<uint32_t>(g->heat.level());
    mem_copy(value, &level, sizeof(level));
    return 0u;
}

/* The object, or null. */
void *make() noexcept {
    if (kpi_OSKextLoadKextWithIdentifier("com.apple.driver.AppleSMC") != 0) return nullptr;
    uint32_t bytes = kpi_OSMetaClass_getClassSize(&kpi_gMetaClass_AppleSMC);
    if (bytes == 0u || bytes > kMostBytes) return nullptr;
    bytes = bytes < kLeastBytes ? kLeastBytes : (bytes + 15u) & ~15u;
    void *mod = kpi_OSMetaClass_preModLoad("com.apple.driver.FairPlayIOKit");
    const bool named = mod && g->meta.init("MalumMT6893HeatKey", &kpi_gMetaClass_AppleSMC, bytes, no_factory);
    if (mod) kpi_OSMetaClass_postModLoad(mod);
    if (!named) return nullptr;
    /* An IOService whose further methods, those of an SMC, do nothing. */
    constexpr uint32_t kSlots = kpi::kVtableSlotsAppleSMC, kOurs = kpi::kVtableSlotsIOService;
    static_assert(kSlots > kSlotReadKey && kSlotReadKey >= kOurs);
    auto *table = static_cast<uint64_t *>(kpi_IOMallocData((kSlots + 2u) * sizeof(uint64_t)));
    void *object = kpi_IOMallocData(bytes);
    if (!table || !object) return nullptr;
    for (uint32_t i = 0u; i < kSlots + 2u; ++i)
        table[i] = i < kOurs + 2u ? kpi_vtable_IOService[i] : reinterpret_cast<uint64_t>(unsupported);
    uint64_t *vptr = table + 2;
    set_vslot(vptr, kpi::kSlotDtorD1, keep);
    set_vslot(vptr, kpi::kSlotDtorD0, keep);
    set_vslot(vptr, kpi::kSlotGetMetaClass, meta_class);
    set_vslot(vptr, kSlotReadKey, read_key);
    mem_zero(object, bytes);
    auto *service = static_cast<IOService *>(object);
    kpi_IOService_ctor(service, g->meta.as_meta());
    install_vptr(service, vptr);
    kpi_OSMetaClass_instanceConstructed(g->meta.as_meta());
    if (!kpi_IOService_init(service, nullptr)) return nullptr;
    kpi_IORegistryEntry_setName(service, "MalumMT6893HeatKey", nullptr);
    return object;
}

} // namespace

void start() noexcept {
    IOService *node = mt6893_hid::find_node(kNode);
    const bool wanted = mt6893_hid::number_arg("malum_heat_warning", 0) == 1;
    if (!node) {
        if (wanted) klog("[MT6893-HEAT] off: not in the device tree\n");
        return;
    }
    kpi_OSObject_release(reinterpret_cast<const OSObject *>(node));
    g = wanted ? static_cast<State *>(kpi_IOMallocData(sizeof(State))) : nullptr;
    if (g) mem_zero(g, sizeof(*g));
    void *const object = g ? make() : nullptr;
    /* In any case: Apple's driver waits for it without a limit, and the registry would never come to rest. Without an object it gives up. */
    kpi_IOService_publishResource(kResource, static_cast<OSObject *>(object));
    klog("[MT6893-HEAT] %s\n", object   ? "macOS will be told when the clocks go down from heat"
                               : wanted ? "NO WARNING: AppleSMC is not the known one"
                                        : "off");
}

} // namespace malum::mt6893_heat
