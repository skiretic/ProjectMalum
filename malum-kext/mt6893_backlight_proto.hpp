#pragma once
/* The Retroid Pocket 4 Pro's backlight: the MT6893's display PWM on GPIO40, and the brightness that macOS sees of it.
 * Without the kernel, for tests/mt6893_backlight_test.cpp.
 *
 * macOS takes the panel for an external display that sets its brightness through a HID device, as Apple's own displays
 * do: usage page 0x80 (monitor), a feature of usage 0x82/0x10 (brightness) in hundredths of nits. BrightnessControl
 * finds the display that belongs to it by the container ID that both have. */

#include <stddef.h>
#include <stdint.h>

namespace malum::mt6893_backlight {

inline constexpr uint64_t kPwmPhys = 0x1100E000ULL, kGpioPhys = 0x10005000ULL;
inline constexpr size_t kBlockBytes = 0x1000u;

inline constexpr uint32_t kPwmEnable = 0x00u; /* bit 0 */
inline constexpr uint32_t kPwmCommit = 0x0Cu; /* 1, then 0: the next period takes the duty over */
inline constexpr uint32_t kPwmDuty = 0x1Cu;   /* bits 11:0: period - 1; from bit 16: how long the output is high */
inline constexpr uint32_t kPeriodMask = 0xFFFu, kHighShift = 16u;
inline constexpr uint32_t kFullDuty = 0x3FFu; /* 26 MHz / 1024 */

/* With the display pipe stopped the PWM's output floats high, which is full brightness whatever the duty. So "off" also
 * takes the pin away from the PWM and drives it low, as Linux does. */
inline constexpr uint32_t kPin = 40u, kPinFunction = 1u;
inline constexpr uint32_t kPinMode = 0x300u + kPin / 8u * 0x10u, kPinModeShift = kPin % 8u * 4u;
inline constexpr uint32_t kPinDirection = kPin / 32u * 0x10u, kPinOutput = 0x100u + kPin / 32u * 0x10u;
inline constexpr uint32_t kPinBit = 1u << kPin % 32u;

/* Nobody has measured the panel. macOS starts a display that it does not know at 150 nits, and the loader leaves level
 * 60 of 255: with 639 nits for the full duty these are the same. The steps are linear, as Linux's 255 are. */
inline constexpr uint32_t kMaxCentinits = 63900u;
inline constexpr uint32_t kDefaultFloor = 8u, kHighestFloor = 60u; /* of 255; the slider's lower end */

inline constexpr uint32_t duty_of_level(uint32_t level) noexcept { return level * kFullDuty / 255u; }
inline constexpr uint32_t duty_of(uint32_t centinits) noexcept {
    return centinits >= kMaxCentinits ? kFullDuty : (centinits * kFullDuty + kMaxCentinits / 2u) / kMaxCentinits;
}
inline constexpr uint32_t centinits_of(uint32_t duty) noexcept {
    return duty >= kFullDuty ? kMaxCentinits : (duty * kMaxCentinits + kFullDuty / 2u) / kFullDuty;
}

inline constexpr uint32_t kReportBytes = 2u;
inline constexpr uint8_t kDescriptor[] = {
    0x05, 0x80, 0x09, 0x01, 0xA1, 0x01,       /* Monitor, Monitor Control, application */
    0x05, 0x82, 0x09, 0x10,                   /*   VESA Virtual Controls, Brightness */
    0x17, 0x00, 0x00, 0x00, 0x00,             /*   logical minimum, filled in */
    0x27, 0x9C, 0xF9, 0x00, 0x00,             /*   logical maximum 63900 */
    0x37, 0x00, 0x00, 0x00, 0x00,             /*   physical minimum, filled in */
    0x47, 0x9C, 0xF9, 0x00, 0x00,             /*   physical maximum */
    0x67, 0xE1, 0x00, 0x00, 0x01, 0x55, 0x0E, /*   candela, times 10^-2 */
    0x75, 0x10, 0x95, 0x01, 0xB1, 0x02,       /*   16 bits, a feature */
    0xC0,
};
inline constexpr uint32_t kLogicalMinimumAt = 11u, kPhysicalMinimumAt = 21u;

inline void write_descriptor(uint8_t (&out)[sizeof(kDescriptor)], uint32_t floor_centinits) noexcept {
    for (uint32_t i = 0u; i < sizeof(kDescriptor); ++i)
        out[i] = kDescriptor[i];
    for (uint32_t i = 0u; i < 4u; ++i)
        out[kLogicalMinimumAt + i] = out[kPhysicalMinimumAt + i] = static_cast<uint8_t>(floor_centinits >> 8u * i);
}

/* `Registers` has rd32(offset) and wr32(offset, value). One caller at a time. */
template <class Registers> class Backlight {
  public:
    /* Changes nothing. False if this is not a PWM as Linux or the loader leaves it. */
    bool start(const Registers *pwm, const Registers *gpio, uint32_t floor_level) noexcept {
        pwm_ = pwm;
        gpio_ = gpio;
        const uint32_t duty = pwm_->rd32(kPwmDuty), mode = pin_mode();
        if ((pwm_->rd32(kPwmEnable) & 1u) == 0u || (duty & kPeriodMask) != kFullDuty || mode > kPinFunction) return false;
        floor_ = centinits_of(duty_of_level(floor_level > kHighestFloor ? kHighestFloor : floor_level == 0u ? 1u : floor_level));
        lit_ = mode == kPinFunction ? duty >> kHighShift : 0u;
        if (lit_ > kFullDuty) lit_ = kFullDuty;
        wanted_ = lit_;
        value_ = clamp(centinits_of(lit_));
        return true;
    }

    /* What macOS reads: never outside of what the descriptor says, or macOS does not believe it. */
    uint32_t centinits() const noexcept { return value_; }
    uint32_t floor_centinits() const noexcept { return floor_; }
    uint32_t duty() const noexcept { return lit_; }
    uint32_t wanted() const noexcept { return wanted_; }
    bool is_on() const noexcept { return on_; }

    /* macOS first writes back what it has read. That leaves the loader's level as it is, even one below the floor. */
    void set(uint32_t centinits) noexcept {
        centinits = clamp(centinits);
        if (centinits == value_) return;
        value_ = centinits;
        wanted_ = duty_of(centinits);
        if (on_) light(wanted_);
    }

    void power(bool on) noexcept {
        if (on == on_) return;
        on_ = on;
        light(on ? wanted_ : 0u);
    }

    /* For a panic: a message that nobody can see is lost. */
    void show() noexcept {
        if (lit_ < duty_of(floor_)) light(wanted_ < duty_of(floor_) ? duty_of(floor_) : wanted_);
    }

  private:
    uint32_t clamp(uint32_t centinits) const noexcept {
        return centinits < floor_ ? floor_ : centinits > kMaxCentinits ? kMaxCentinits : centinits;
    }
    uint32_t pin_mode() const noexcept { return gpio_->rd32(kPinMode) >> kPinModeShift & 0xFu; }
    void set_pin_mode(uint32_t mode) noexcept {
        gpio_->wr32(kPinMode, (gpio_->rd32(kPinMode) & ~(0xFu << kPinModeShift)) | mode << kPinModeShift);
    }

    void light(uint32_t duty) noexcept {
        if (duty == lit_) return;
        if (duty == 0u) {
            gpio_->wr32(kPinOutput, gpio_->rd32(kPinOutput) & ~kPinBit);
            gpio_->wr32(kPinDirection, gpio_->rd32(kPinDirection) | kPinBit);
            set_pin_mode(0u);
        }
        pwm_->wr32(kPwmDuty, kFullDuty | duty << kHighShift);
        pwm_->wr32(kPwmCommit, 1u);
        pwm_->wr32(kPwmCommit, 0u);
        if (lit_ == 0u) set_pin_mode(kPinFunction); /* after the duty, or the old one shows */
        lit_ = duty;
    }

    const Registers *pwm_ = nullptr, *gpio_ = nullptr;
    uint32_t floor_ = 0u, value_ = 0u, wanted_ = 0u, lit_ = 0u;
    bool on_ = true;
};

} // namespace malum::mt6893_backlight
