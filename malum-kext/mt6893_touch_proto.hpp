#pragma once
/* Pure, host-testable parts of the Retroid Pocket 4 Pro's touchscreen and volume keys (mt6893_touch.cpp,
 * mt6893_buttons.cpp): the chip's commands and frames, what a finger does, the HID reports, the key register.
 *
 * The touch chip is a Hynitron of the CST3xx family at address 0x1A of I2C0, 100 kHz. Its registers are 16 bits, high byte
 * first. It wants the register number and the data of a read in two transfers, each with a stop. A frame at D000 is
 * valid if byte 6 is AB, and must be acknowledged with D0 00 AB:
 *   byte 0: finger number (7:4), state (3:1, 3 = down); 1 and 3: x; 2 and 3: y; 4: pressure; 5: fingers
 * X counts against the panel's. */

#include <stddef.h>
#include <stdint.h>

#include "mt6893_orientation.hpp"

namespace malum::mt6893_touch {

using namespace mt6893_orientation;

inline constexpr uint8_t kChipAddress = 0x1Au;
inline constexpr uint8_t kInfoStart[] = {0xD1u, 0x01u}, kInfoEnd[] = {0xD1u, 0x09u};
inline constexpr uint8_t kCheckRegister[] = {0xD1u, 0xFCu}, kVersionRegister[] = {0xD2u, 0x08u};
inline constexpr uint8_t kFrameRegister[] = {0xD0u, 0x00u}, kAcknowledge[] = {0xD0u, 0x00u, 0xABu};
inline constexpr uint32_t kFrameBytes = 7u;

/* All that is ever sent to the chip. Its firmware can be overwritten over the same wires, with commands from A0 on. */
inline constexpr bool write_allowed(const uint8_t *data, uint32_t length) noexcept {
    const auto is = [&](const uint8_t *allowed, uint32_t bytes) {
        if (length != bytes) return false;
        for (uint32_t i = 0u; i < bytes; ++i)
            if (data[i] != allowed[i]) return false;
        return true;
    };
    return is(kInfoStart, 2u) || is(kInfoEnd, 2u) || is(kCheckRegister, 2u) || is(kVersionRegister, 2u) ||
           is(kFrameRegister, 2u) || is(kAcknowledge, 3u);
}
inline constexpr bool check_code_valid(const uint8_t (&reply)[4]) noexcept {
    return reply[2] == 0xCAu && reply[3] == 0xCAu;
}

struct Touch {
    bool down;
    uint8_t finger;
    Vector at; /* the panel's pixels */
};

/* The first finger of a frame. False: nothing new, or not a frame. */
inline constexpr bool decode_frame(const uint8_t (&f)[kFrameBytes], Touch &out) noexcept {
    constexpr uint32_t kFingers = 5u, kDown = 3u;
    if (f[6] != 0xABu || f[0] == 0xABu) return false;
    const uint32_t fingers = f[5] & 0x7Fu;
    if (fingers > kFingers) return false;
    if (fingers == 0u) {
        out = {false, 0u, {0, 0}};
        return true;
    }
    const int32_t x = f[1] << 4 | f[3] >> 4, y = f[2] << 4 | (f[3] & 0xF);
    if (x >= kPanelWidth || y >= kPanelHeight) return false;
    out = {(f[0] >> 1 & 7u) == kDown, static_cast<uint8_t>(f[0] >> 4), {kPanelWidth - 1 - x, y}};
    return true;
}

/* --- HID --------------------------------------------------------------------------------------------------------- */

inline constexpr int32_t kLogicalMax = 32767; /* both axes, whatever the picture's shape */
inline constexpr uint8_t kPressed = 1u << 0, kSecondary = 1u << 1, kInRange = 1u << 2;

struct TouchReport {
    uint8_t bits, x_low, x_high, y_low, y_high;
    constexpr bool operator==(const TouchReport &) const = default;
};
static_assert(sizeof(TouchReport) == 5u);

inline constexpr TouchReport touch_report(uint8_t bits, Vector panel, uint32_t quarters) noexcept {
    const Vector size = picture_size(quarters), p = place(panel, quarters);
    const uint32_t x = static_cast<uint32_t>(p.x * kLogicalMax / (size.x - 1));
    const uint32_t y = static_cast<uint32_t>(p.y * kLogicalMax / (size.y - 1));
    return {bits, static_cast<uint8_t>(x), static_cast<uint8_t>(x >> 8), static_cast<uint8_t>(y),
            static_cast<uint8_t>(y >> 8)};
}

/* One finger on a touchscreen: malum_touch=3. The barrel switch is the secondary click. */
inline constexpr uint8_t kDigitizerDescriptor[] = {
    0x05, 0x0D, 0x09, 0x04, 0xA1, 0x01,             /* Digitizer, Touch Screen, application */
    0x09, 0x22, 0xA1, 0x02,                         /*   Finger, logical */
    0x09, 0x42, 0x09, 0x44, 0x09, 0x32,             /*     Tip Switch, Barrel Switch, In Range */
    0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x03, /*     one bit each */
    0x81, 0x02, 0x95, 0x05, 0x81, 0x03,             /*     5 bits unused */
    0x05, 0x01, 0x09, 0x30, 0x09, 0x31,             /*     X, Y */
    0x26, 0xFF, 0x7F, 0x75, 0x10, 0x95, 0x02,       /*     0 to 32767, two bytes each */
    0x81, 0x02,                                     /*     absolute */
    0xC0, 0xC0,
};
/* The same report as a mouse with absolute positions, like a virtual machine's tablet: the default. */
inline constexpr uint8_t kTabletDescriptor[] = {
    0x05, 0x01, 0x09, 0x02, 0xA1, 0x01, 0x09, 0x01, 0xA1, 0x00, /* Mouse, Pointer */
    0x05, 0x09, 0x19, 0x01, 0x29, 0x02, 0x15, 0x00, 0x25, 0x01, /*     buttons 1 and 2 */
    0x75, 0x01, 0x95, 0x02, 0x81, 0x02, 0x95, 0x06, 0x81, 0x03, /*     6 bits unused */
    0x05, 0x01, 0x09, 0x30, 0x09, 0x31,                         /*     X, Y */
    0x26, 0xFF, 0x7F, 0x75, 0x10, 0x95, 0x02, 0x81, 0x02,       /*     absolute */
    0xC0, 0xC0,
};

/* One finger as a pointer with two buttons. Putting it down only moves the pointer: a tap clicks when it ends, a
 * movement presses at the place where it started and drags, resting the finger is a secondary click. A button goes up while
 * the finger is still in range, and only then does the finger leave: with both in one report, macOS kept the button of the
 * digitizer pressed. */
class Finger {
  public:
    static constexpr uint32_t kHoldMs = 600u, kClickMs = 30u, kLiftMs = 16u;
    static constexpr int32_t kStill = 14; /* pixels, about 1 mm */

    explicit constexpr Finger(uint32_t quarters = 0u) noexcept : quarters_(quarters) {}

    /* Call with every frame, and at least every few hundredths of a second in between. `touch` is the last one. */
    TouchReport update(uint32_t now_ms, const Touch &touch) noexcept {
        const bool other = touch.down && state_ != State::Up && touch.finger != finger_;
        switch (state_) {
        case State::Up:
            if (!touch.down) break;
            start_ = at_ = touch.at;
            finger_ = touch.finger;
            since_ = now_ms;
            state_ = State::Waiting;
            break;
        case State::Waiting:
            if (!touch.down || other) {
                since_ = now_ms;
                at_ = start_;
                state_ = State::Clicking;
            } else if (moved(touch.at)) {
                state_ = State::Pressing; /* pressed at the start first, then it follows */
            } else if (now_ms - since_ >= kHoldMs) {
                state_ = State::Secondary;
            }
            break;
        case State::Pressing:
        case State::Dragging:
        case State::Secondary:
            if (!touch.down || other) {
                lift(now_ms);
            } else if (state_ != State::Secondary) {
                state_ = State::Dragging;
                at_ = touch.at;
            }
            break;
        case State::Clicking:
            if (now_ms - since_ >= kClickMs) lift(now_ms);
            break;
        case State::Lifting:
            if (now_ms - since_ >= kLiftMs) state_ = State::Up;
            break;
        }
        return report();
    }

    /* The chip went silent: every button up, and no click. */
    TouchReport release(uint32_t now_ms) noexcept {
        if (state_ == State::Waiting)
            state_ = State::Up;
        else if (state_ != State::Up && state_ != State::Lifting)
            lift(now_ms);
        return report();
    }
    bool busy() const noexcept { return state_ != State::Up; }

  private:
    enum class State : uint8_t { Up, Waiting, Pressing, Dragging, Secondary, Clicking, Lifting };

    void lift(uint32_t now_ms) noexcept {
        since_ = now_ms;
        state_ = State::Lifting;
    }
    bool moved(Vector to) const noexcept {
        const int32_t dx = to.x - start_.x, dy = to.y - start_.y;
        return dx * dx + dy * dy > kStill * kStill;
    }
    TouchReport report() const noexcept {
        uint8_t bits = state_ == State::Up ? 0u : kInRange;
        if (state_ == State::Pressing || state_ == State::Dragging || state_ == State::Clicking)
            bits |= kPressed;
        if (state_ == State::Secondary) bits |= kSecondary;
        return touch_report(bits, at_, quarters_);
    }

    uint32_t quarters_, since_ = 0u;
    Vector start_ = {}, at_ = {};
    uint8_t finger_ = 0u;
    State state_ = State::Up;
};

/* --- Volume keys --------------------------------------------------------------------------------------------------- */

/* The keypad block's first key register: a 0 is a pressed key. */
inline constexpr uint32_t kVolumeUpKey = 1u << 0, kVolumeDownKey = 1u << 1;
inline constexpr uint8_t kVolumeUp = 1u << 0, kVolumeDown = 1u << 1; /* the report */

inline constexpr uint8_t kButtonsDescriptor[] = {
    0x05, 0x0C, 0x09, 0x01, 0xA1, 0x01,             /* Consumer, Consumer Control, application */
    0x09, 0xE9, 0x09, 0xEA, 0x15, 0x00, 0x25, 0x01, /*   volume up, volume down */
    0x75, 0x01, 0x95, 0x02, 0x81, 0x02,             /*   one bit each */
    0x95, 0x06, 0x81, 0x03, 0xC0,                   /*   6 bits unused */
};

/* Two looks in a row must agree. A register that reads as nothing but pressed keys is not a keypad. */
class VolumeKeys {
  public:
    uint8_t update(uint32_t key_register) noexcept {
        const uint32_t keys = key_register & 0xFFFFu;
        const uint8_t seen = keys == 0u
                                 ? 0u
                                 : static_cast<uint8_t>(((keys & kVolumeUpKey) == 0u ? kVolumeUp : 0u) |
                                                        ((keys & kVolumeDownKey) == 0u ? kVolumeDown : 0u));
        if (seen == last_) held_ = seen;
        last_ = seen;
        return held_;
    }

  private:
    uint8_t last_ = 0u, held_ = 0u;
};

} // namespace malum::mt6893_touch
