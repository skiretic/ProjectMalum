/* What mt6893_audio_path.hpp needs of the kernel: registers, the power chip, the amplifiers' bus. */

#include <stdint.h>

#include "malum_platform.hpp"
#include "mt6893_audio_hw.hpp"
#include "mt6893_audio_path.hpp"
#include "mt6893_i2c.hpp"
#include "mt6893_pmic.hpp"
#include "mt6893_safety.hpp"
#include "vma2_kpi.hpp"

namespace malum::mt6893_audio::hw {
namespace {

constexpr const char *kNode = "/arm-io/mt6893-audio"; /* pack.py --speaker-tuning */

struct Kernel {
    class Amplifier {
      public:
        Amplifier(Kernel &, uint8_t address) noexcept
            : bus_(mt6893_i2c::Bus::I2c7, 200u), address_(address) {}
        bool read(uint8_t reg, uint8_t &value) noexcept { return bus_.read(address_, reg, &value, 1u); }
        bool write(uint8_t reg, uint8_t value) noexcept {
            const uint8_t data[2] = {reg, value};
            return bus_.write(address_, data, sizeof(data));
        }

      private:
        mt6893_i2c::Session bus_;
        uint8_t address_;
    };

    uint32_t read(Block block, uint32_t reg) noexcept { return regs[static_cast<uint32_t>(block)].rd32(reg); }
    void write(Block block, uint32_t reg, uint32_t value) noexcept {
        if (block == Block::Afe && !afe_write_allowed(reg, value)) {
            klog("[MT6893-AUDIO] BUG: %#x to AFE register %#x, not written\n", value, reg);
            return;
        }
        if (block == Block::Afe && reg == kGain && __atomic_load_n(&muted, __ATOMIC_ACQUIRE)) value = 0u;
        regs[static_cast<uint32_t>(block)].wr32(reg, value);
    }
    /* One session for each write: the safety layer needs the power chip, too. */
    bool pmic(uint16_t reg, uint16_t mask, uint16_t value) noexcept {
        mt6893_pmic::Session chip(200u);
        uint16_t now = 0u;
        const bool good = mask == 0xFFFFu ? chip.update(reg, mask, value)
                                          : chip.read(reg, now) && chip.update_from(now, reg, mask, value);
        if (!good) klog("[MT6893-AUDIO] codec register %#x, bits %#x: not set to %#x\n", reg, mask, value);
        return good;
    }
    bool pmic_read(uint16_t reg, uint16_t &value) noexcept {
        return mt6893_pmic::Session(200u).read(reg, value);
    }
    bool amplifiers_ready() noexcept { return mt6893_safety::amplifiers_confirmed(); }
    bool amplifiers_off() noexcept { return mt6893_safety::amplifiers_off(200u, false); }
    const uint8_t *tuning() noexcept { return have_tuning ? settings : nullptr; }
    uint32_t word_mode() noexcept { return word; }
    void wait_us(uint32_t us) noexcept {
        if (us >= 500u)
            kpi_IOSleep((us + 999u) / 1000u);
        else
            kpi_IODelay(us);
    }
    void say(const char *what) noexcept { klog("[MT6893-AUDIO] %s\n", what); }

    MmioRegion regs[kBlocks] = {};
    uint8_t settings[mt6893_i2c::kTuningBytes] = {};
    bool have_tuning = false;
    bool muted = false; /* atomic, for good */
    uint32_t word = kDl1WordTop;
};

constinit Kernel g_kernel;
constinit Path<Kernel> g_path(g_kernel);
uint32_t g_taken = 0u;
bool g_open = false, g_ended = false; /* atomic: no start after the halt has begun */
uint64_t g_ring = 0u;                 /* atomic, 0: not playing */
uint32_t g_ring_bytes = 0u;

class Turn {
  public:
    explicit Turn(uint32_t wait_ms = ~0u) noexcept {
        for (uint32_t waited = 0u; __atomic_exchange_n(&g_taken, 1u, __ATOMIC_ACQUIRE) != 0u; ++waited) {
            if (wait_ms != ~0u && waited >= wait_ms) return;
            kpi_IOSleep(1u);
        }
        held_ = true;
    }
    ~Turn() noexcept {
        if (held_) __atomic_store_n(&g_taken, 0u, __ATOMIC_RELEASE);
    }
    Turn(const Turn &) = delete;
    Turn &operator=(const Turn &) = delete;
    explicit operator bool() const noexcept { return held_; }

  private:
    bool held_ = false;
};

IORegistryEntry *node() noexcept {
    const IORegistryPlane *plane = kpi_IORegistryEntry_getPlane("IODeviceTree");
    return plane ? kpi_IORegistryEntry_fromPath(kNode, plane, nullptr, nullptr, nullptr) : nullptr;
}

void take_tuning(IORegistryEntry *from) noexcept {
    OSObject *const property = kpi_IORegistryEntry_copyProperty(from, "speaker-tuning");
    if (!property) return;
    if (kpi_OSData_getLength(property) == sizeof(g_kernel.settings)) {
        mem_copy(g_kernel.settings, kpi_OSData_getBytesNoCopy(property), sizeof(g_kernel.settings));
        g_kernel.have_tuning = mt6893_i2c::set_amplifier_tuning(g_kernel.settings, sizeof(g_kernel.settings));
    }
    kpi_OSObject_release(property);
}

void publish_ring() noexcept {
    if (!g_path.running()) __atomic_store_n(&g_ring, 0u, __ATOMIC_RELEASE);
}

} // namespace

bool open() noexcept {
    IORegistryEntry *const from = node();
    if (!from) {
        klog("[MT6893-AUDIO] not this machine, or an image without --speaker-tuning\n");
        return false;
    }
    take_tuning(from);
    if (!g_kernel.have_tuning) {
        klog("[MT6893-AUDIO] the speaker settings of the image are not the known ones\n");
        return false;
    }
    uint32_t word = 1u;
    if (kpi_PE_parse_boot_argn("malum_audio_word", &word, sizeof(word)) && word == 2u)
        g_kernel.word = kDl1Word32;
    for (uint32_t i = 0u; i < kBlocks; ++i)
        if (!g_kernel.regs[i].map(kBlockInfo[i].phys, kBlockInfo[i].bytes)) {
            klog("[MT6893-AUDIO] could not map %#llx\n", kBlockInfo[i].phys);
            return false;
        }
    Turn turn;
    g_open = g_path.open();
    return g_open;
}

bool start(uint64_t phys, uint32_t bytes) noexcept {
    Turn turn;
    if (!g_open || __atomic_load_n(&g_ended, __ATOMIC_ACQUIRE) || !g_path.start(phys, bytes)) return false;
    g_ring_bytes = bytes;
    __atomic_store_n(&g_ring, phys, __ATOMIC_RELEASE);
    return true;
}

bool position(uint32_t &at) noexcept {
    const uint64_t ring = __atomic_load_n(&g_ring, __ATOMIC_ACQUIRE);
    if (ring == 0u) return false;
    const uint32_t offset = g_kernel.read(Block::Afe, kDl1Position) - static_cast<uint32_t>(ring);
    if (offset >= g_ring_bytes) return false;
    at = offset;
    return true;
}

bool tick() noexcept {
    Turn turn;
    const bool good = g_path.tick();
    publish_ring();
    return good;
}

void stop() noexcept {
    Turn turn;
    g_path.stop();
    __atomic_store_n(&g_ring, 0u, __ATOMIC_RELEASE); /* last: until here mute() may be needed */
}

void rest() noexcept {
    Turn turn;
    g_path.rest();
}

bool quiesce(uint32_t wait_ms) noexcept {
    __atomic_store_n(&g_ended, true, __ATOMIC_RELEASE);
    if (!g_open) return true;
    Turn turn(wait_ms);
    if (!turn) return false;
    g_path.quick_stop();
    __atomic_store_n(&g_ring, 0u, __ATOMIC_RELEASE);
    return true;
}

void mute() noexcept {
    __atomic_store_n(&g_kernel.muted, true, __ATOMIC_RELEASE);
    /* Without a ring the front end may be without a clock, and there is nothing to be heard. */
    if (__atomic_load_n(&g_ring, __ATOMIC_ACQUIRE) != 0u) g_kernel.write(Block::Afe, kGain, 0u);
}

} // namespace malum::mt6893_audio::hw
