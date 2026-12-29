/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */
#include "cyw43455_radio.hpp"

#include "cyw43455_link.hpp"

inline void *operator new(size_t, void *memory) noexcept {
    return memory;
}

namespace malum::wifi_native {
namespace {

constexpr RadioIdentity kIdentity{
    "MalumCYW43455Controller", "MalumCYW43455Infrastructure", "CYW43455",
    "CYW43455Faults",          "Broadcom CYW43455 SDIO",      "Broadcom CYW43455 rev 6"};

class Cyw43455Radio final : public RadioDevice {
  public:
    Cyw43455Radio(bool is_d0, const MmioRegion &firmware, const FirmwareDescriptor &descriptor,
                  IdentifyChip identify, uint32_t fast, uint32_t diagnostics, IOLock *lock) noexcept
        : firmware_(firmware), descriptor_(descriptor), identify_(identify), is_d0_(is_d0), fast_(fast),
          diagnostics_(diagnostics), lock_(lock) {}
    ~Cyw43455Radio() { kpi_IOLockFree(lock_); }

    const RadioIdentity &identity() const noexcept override { return kIdentity; }
    RadioLink &link() noexcept override { return radio_; }
    bool start(const RadioEvents &events, uint8_t (&address)[6]) noexcept override;
    void stop() noexcept override;
    void dispose() noexcept override;
    void begin_work() noexcept override;
    void begin_pass() noexcept override { host_.begin_firmware_probe(); }
    bool rest(Pace pace, bool moved) noexcept override;
    void wake() noexcept override;
    void board_power(uint8_t (&quarter_dbm)[2]) noexcept override {
        read_board_power(firmware_, descriptor_, quarter_dbm);
    }
    uint32_t options_in_use() noexcept override;

  private:
    void stop_dat1() noexcept;

    MmioRegion firmware_;
    const FirmwareDescriptor descriptor_;
    const IdentifyChip identify_;
    const bool is_d0_;
    const uint32_t fast_, diagnostics_;
    alignas(sdio::Dat1Interrupt) uint8_t dat1_memory_[sizeof(sdio::Dat1Interrupt)];
    IOLock *const lock_;                  // Held to change dat1_, and by wake() while it uses it.
    sdio::Dat1Interrupt *dat1_ = nullptr; // Set while the worker may be asleep in its wait().

    sdio::Bcm2712Host host_;
    Backplane bus_{host_};
    ControlLink radio_{bus_};
};

// Every wait inside is bounded.
[[gnu::cold, clang::minsize]] bool Cyw43455Radio::start(const RadioEvents &events,
                                                        uint8_t (&address)[6]) noexcept {
    WlanCores cores{};
    if (!host_.initialize(is_d0_) || !identify_(host_, bus_, cores, true)) return false;
    host_.fast().allow(fast_);
    radio_.set_fast(fast_);
    radio_.set_diagnostics(diagnostics_);
    radio_.set_counters(*events.counters);
    radio_.set_during_scan(events.during_scan, events.context);
    host_.begin_firmware_probe();
    if (!start_radio(host_, bus_, cores, firmware_, descriptor_, radio_, address) ||
        !radio_.prepare_station(events.received, events.authentication, events.roam_started, events.context))
        return false;
    host_.enable_dma();
    klog("[MALUM-WIFI-NATIVE] link: %s, %s (malum_wifi_fast=%u)\n",
         host_.ddr50() ? "DDR50" : "50 MHz high speed", host_.fast().on(kFastDma) ? "DMA" : "PIO", fast_);
    return true;
}

[[gnu::cold]] void Cyw43455Radio::stop_dat1() noexcept {
    kpi_IOLockLock(lock_);
    auto *dat1 = dat1_;
    dat1_ = nullptr;
    kpi_IOLockUnlock(lock_);
    if (dat1) dat1->~Dat1Interrupt();
}

[[gnu::cold, clang::minsize]] void Cyw43455Radio::stop() noexcept {
    stop_dat1();
    host_.shutdown();
    // The bus window and the link's sequence numbers belong to the firmware that has just gone.
    radio_.~ControlLink();
    bus_.~Backplane();
    new (&bus_) Backplane(host_);
    new (&radio_) ControlLink(bus_);
}

[[gnu::cold, clang::minsize]] void Cyw43455Radio::dispose() noexcept {
    stop_dat1();
    this->~Cyw43455Radio();
    kpi_IOFreeData(this, sizeof(*this));
}

// Without the interrupt the worker polls, so a failure here only costs speed.
[[gnu::cold]] void Cyw43455Radio::begin_work() noexcept {
    if (!(fast_ & kFastIrq)) return;
    auto *dat1 = new (dat1_memory_) sdio::Dat1Interrupt(host_);
    if (!dat1->start()) {
        klog("[MALUM-WIFI-NATIVE] no DAT1 interrupt; polling instead\n");
        dat1->~Dat1Interrupt();
        return;
    }
    kpi_IOLockLock(lock_);
    dat1_ = dat1;
    kpi_IOLockUnlock(lock_);
}

bool Cyw43455Radio::rest(Pace pace, bool moved) noexcept {
    // Ported from Pectin (github.com/Cosmo/pectin, e46f20bc) by FynnHicken; MIT license.
    if (radio_.has_rx_pending()) return true;
    if (moved && (fast_ & kFastBusy)) return true;
    const bool active = pace == Pace::Active;
    const unsigned idle_ms = active ? 1u : (pace == Pace::Off ? 20u : 10u);
    auto *dat1 = dat1_; // Only this thread changes it.
    if (!dat1) {
        kpi_IOSleep(idle_ms);
        return true;
    }
    if (!dat1->rearm_after_drain((fast_ & kFastBusy) ? 8u : 0u)) return false;
    const unsigned wait_ms = active ? 5u : (pace == Pace::Linked ? 100u : idle_ms);
    uint64_t now = 0, delta = 0;
    kpi_clock_get_uptime(&now);
    kpi_nanoseconds_to_absolutetime(static_cast<uint64_t>(wait_ms) * 1000000ull, &delta);
    (void)dat1->wait(now + delta);
    return true;
}

void Cyw43455Radio::wake() noexcept {
    kpi_IOLockLock(lock_);
    if (dat1_) dat1_->kick();
    kpi_IOLockUnlock(lock_);
}

uint32_t Cyw43455Radio::options_in_use() noexcept {
    return (fast_ & ~(kFastDdr50 | kFastDma | kFastIrq)) | (host_.ddr50() ? kFastDdr50 : 0u) |
           (host_.fast().on(kFastDma) ? kFastDma : 0u) | (dat1_ ? kFastIrq : 0u);
}

} // namespace

RadioDevice *make_cyw43455_radio(bool is_d0, const MmioRegion &firmware, const FirmwareDescriptor &descriptor,
                                 IdentifyChip identify, uint32_t fast, uint32_t diagnostics) noexcept {
    IOLock *lock = kpi_IOLockAlloc();
    if (!lock) return nullptr;
    void *memory = kpi_IOMallocData(sizeof(Cyw43455Radio));
    if (!memory) {
        kpi_IOLockFree(lock);
        return nullptr;
    }
    return new (memory) Cyw43455Radio(is_d0, firmware, descriptor, identify, fast, diagnostics, lock);
}

} // namespace malum::wifi_native
