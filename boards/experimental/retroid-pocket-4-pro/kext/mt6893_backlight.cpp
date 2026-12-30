// SPDX-License-Identifier: MIT
/* The Retroid Pocket 4 Pro's backlight for macOS (mt6893_backlight_proto.hpp): the slider in System Settings and Control
 * Center, the brightness keys of keyboards, dark while the display sleeps. macOS keeps the level over a restart itself.
 *
 * The loader leaves the PWM running. Nothing is written until macOS wants another level.
 *
 * Boot-args: malum_backlight=0 leaves the backlight alone, malum_backlight_min=LEVEL is the slider's lower end (1 to 60
 * of 255, 8 without it), malum_backlight_log=1 prints every change. */

#include "mt6893_backlight.hpp"

#include "malum_platform.hpp"
#include "mt6893_backlight_proto.hpp"
#include "mt6893_hid.hpp"
#include "mt6893_registry.hpp"
#include "mt6893_sd_power_proto.hpp"
#include "mt6893_touch.hpp"

namespace malum::mt6893_backlight {
namespace {

constexpr uint32_t kMuxValue = 0x0A0u, kMuxStopped = 1u << 23; /* topckgen, disp_pwm_sel */
constexpr uint32_t kLoaderDuty = 0xF0u;                        /* in QEMU: level 60 */

struct State {
    MmioRegion pwm, gpio;
    IOLock *lock;
    IOService *provider;
    Backlight<MmioRegion> light;
    bool simulated, log;
};
State *g;

struct Guard {
    Guard() noexcept { kpi_IOLockLock(g->lock); }
    ~Guard() { kpi_IOLockUnlock(g->lock); }
};

void print(const char *why) noexcept {
    klog("[MT6893-LIGHT] %s: %u.%02u nits, duty %u of 1023, registers %#x %#x, pin %#x\n", why,
         g->light.centinits() / 100u, g->light.centinits() % 100u, g->light.duty(), g->pwm.rd32(kPwmEnable),
         g->pwm.rd32(kPwmDuty), g->gpio.rd32(kPinMode) >> kPinModeShift & 0xFu);
}

/* QEMU has no such registers: memory that starts as the loader leaves them. */
bool simulate() noexcept {
    auto *memory =
        static_cast<platform::UncachedDmaRegion *>(kpi_IOMallocData(sizeof(platform::UncachedDmaRegion)));
    if (!memory) return false;
    mem_zero(memory, sizeof(*memory));
    if (!memory->alloc(2u * kHostPageSize, kHostPageSize) || !g->pwm.map(memory->phys, kBlockBytes) ||
        !g->gpio.map(memory->phys + kHostPageSize, kBlockBytes))
        return false;
    g->pwm.wr32(kPwmEnable, 1u);
    g->pwm.wr32(kPwmDuty, kFullDuty | kLoaderDuty << kHighShift);
    g->gpio.wr32(kPinMode, kPinFunction << kPinModeShift);
    return true;
}

bool open() noexcept {
    if (g->simulated) return simulate();
    MmioRegion top;
    if (!top.map(mt6893_sd::kTopckgenPhys, mt6893_sd::kBlockBytes) || !g->gpio.map(kGpioPhys, kBlockBytes))
        return false;
    if ((top.rd32(kMuxValue) & kMuxStopped) != 0u) { /* then the PWM's registers may not answer */
        klog("[MT6893-LIGHT] the PWM has no clock: %#x\n", top.rd32(kMuxValue));
        return false;
    }
    return g->pwm.map(kPwmPhys, kBlockBytes);
}

/* QEMU: a keyboard with nothing but brightness keys, played by tests/mt6893_pad_feed.py. */
constexpr uint8_t kTestKeys[] = {
    0x05, 0x0C, 0x09, 0x01, 0xA1, 0x01,             /* Consumer, Consumer Control, application */
    0x09, 0x6F, 0x09, 0x70, 0x15, 0x00, 0x25, 0x01, /*   brightness up, down */
    0x75, 0x01, 0x95, 0x02, 0x81, 0x02, 0x95, 0x06, 0x81, 0x03, 0xC0,
};
void play_test_keys(void *) noexcept {
    auto *keys = static_cast<mt6893_hid::Device *>(kpi_IOMallocData(sizeof(mt6893_hid::Device)));
    if (!keys) return;
    *keys = mt6893_hid::device("Test Brightness Keys", kTestKeys, 1u, 0x0Cu, 0x01u);
    keys->transport = "USB"; /* a built-in keyboard's keys are only for a built-in display */
    if (!mt6893_hid::publish(*keys, g->provider)) return;
    for (;;) {
        kpi_IOSleep(20u);
        const auto report = static_cast<uint8_t>(~mt6893_touch::test_keys() >> 8u & 3u);
        (void)mt6893_hid::deliver_change(*keys, &report);
    }
}

/* The control that BrightnessControl.framework looks for: the device tree's node, under that name. */
bool publish() noexcept {
    IOService *service = registry::provider_for(g->provider, "backlight");
    OSObject *table = kpi_OSDictionary_withCapacity(4u);
    if (!service || !table) return false;
    const struct {
        const char *key;
        uint32_t value;
    } entries[] = {
        {"MinNits", float_of_centinits(g->light.floor_centinits())},
        {"MaxNits", float_of_centinits(kMaxCentinits)},
        {"EDRPotentialHeadroom", float_of_centinits(100u)}, /* without it macOS multiplies every level by 0 */
        {"EDRReferenceHeadroom", float_of_centinits(100u)}};
    for (const auto &e : entries) {
        OSObject *number = kpi_OSNumber_withNumber(e.value, 32u);
        if (!number || !kpi_OSDictionary_setObject(table, e.key, number)) return false;
        kpi_OSObject_release(number);
    }
    kpi_IORegistryEntry_setPropObj(service, "ParavirtBrightnessCaps", table);
    kpi_OSObject_release(table);
    kpi_IORegistryEntry_setPropStr(service, "DisplayContainerID", kContainer);
    kpi_IORegistryEntry_setName(service, "AppleParavirtDisplay", nullptr);
    kpi_IOService_registerService(service, 0u);
    return true;
}

} // namespace

void start() noexcept {
    IOService *node = mt6893_hid::find_node("/arm-io/mt6893-backlight");
    const bool simulated = !node;
    if (simulated) node = mt6893_hid::find_node("/arm-io/mt6893-backlight-test");
    if (!node || mt6893_hid::number_arg("malum_backlight", 1) == 0) {
        klog("[MT6893-LIGHT] off\n");
        return;
    }
    g = static_cast<State *>(kpi_IOMallocData(sizeof(State)));
    if (!g) return;
    mem_zero(g, sizeof(*g));
    g->provider = node;
    g->simulated = simulated;
    g->log = mt6893_hid::number_arg("malum_backlight_log", simulated) != 0;
    g->lock = kpi_IOLockAlloc();
    const int floor = mt6893_hid::number_arg("malum_backlight_min", kDefaultFloor);
    g->light = {};
    if (!g->lock || !open() ||
        !g->light.start(&g->pwm, &g->gpio, floor < 0 ? 0u : static_cast<uint32_t>(floor))) {
        if (g->pwm.valid()) print("not as the loader leaves it");
        klog("[MT6893-LIGHT] off: the brightness stays as it is\n");
        g = nullptr; /* what it holds stays allocated, once */
        return;
    }
    print("from the loader");
    klog(publish() ? "[MT6893-LIGHT] brightness control published\n"
                   : "[MT6893-LIGHT] NO BRIGHTNESS CONTROL\n");
    if (g->simulated) (void)kpi_IOCreateThread(play_test_keys, nullptr);
}

bool running() noexcept {
    return g != nullptr;
}

void set(uint64_t nits) noexcept {
    const uint32_t centinits = centinits_of_double(nits);
    if (!g || centinits == 0u) return;
    Guard guard;
    if (g->light.set(centinits) && g->log) print("macOS sets");
}

void set_power(bool on) noexcept {
    if (!g) return;
    Guard guard;
    if (on == g->light.is_on()) return;
    g->light.power(on);
    print(on ? "display on" : "display off");
}

void panicked() noexcept {
    if (g) g->light.show();
}

} // namespace malum::mt6893_backlight
