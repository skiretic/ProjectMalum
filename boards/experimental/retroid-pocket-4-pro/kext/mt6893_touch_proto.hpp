// SPDX-License-Identifier: MIT
#pragma once
/* Pure, host-testable parts of the Retroid Pocket 4 Pro's touchscreen and volume keys (mt6893_touch.cpp,
 * mt6893_buttons.cpp): the chip's commands and frames, what a finger does, the HID reports, the key register.
 *
 * The touch chip is a Hynitron of the CST3xx family at address 0x1A of I2C0, 100 kHz. Its registers are 16 bits, high byte
 * first. It wants the register number and the data of a read in two transfers, each with a stop. A frame at D000 is
 * valid if byte 6 is AB, and must be acknowledged with D0 00 AB:
 *   byte 0: finger number (7:4), state (3:1, 3 = down); 1 and 3: x; 2 and 3: y; 4: pressure; 5: fingers
 * With more fingers, up to five, each has five more bytes like the first five, and AB comes once more behind the last.
 * X counts against the panel's.
 *
 * The chip's commands and frames are as in Linux's drivers/input/touchscreen/hynitron_cstxxx.c (GPL-2.0-only). No
 * code taken. */

#include <stddef.h>
#include <stdint.h>

#include "mt6893_orientation.hpp"

namespace malum::mt6893_touch {

using namespace mt6893_orientation;

inline constexpr uint8_t kChipAddress = 0x1Au;
inline constexpr uint8_t kInfoStart[] = {0xD1u, 0x01u}, kInfoEnd[] = {0xD1u, 0x09u};
inline constexpr uint8_t kCheckRegister[] = {0xD1u, 0xFCu}, kVersionRegister[] = {0xD2u, 0x08u};
inline constexpr uint8_t kFrameRegister[] = {0xD0u, 0x00u}, kMoreFingers[] = {0xD0u, 0x07u},
                         kAcknowledge[] = {0xD0u, 0x00u, 0xABu};
inline constexpr uint32_t kFrameBytes = 7u, kMaxFingers = 5u,
                          kLongFrameBytes = kFrameBytes + 5u * (kMaxFingers - 1u) + 1u;

/* All that is ever sent to the chip. Its firmware can be overwritten over the same wires, with commands from A0 on. */
inline constexpr bool write_allowed(const uint8_t *data, uint32_t length) noexcept {
    const auto is = [&](const uint8_t *allowed, uint32_t bytes) {
        if (length != bytes) return false;
        for (uint32_t i = 0u; i < bytes; ++i)
            if (data[i] != allowed[i]) return false;
        return true;
    };
    return is(kInfoStart, 2u) || is(kInfoEnd, 2u) || is(kCheckRegister, 2u) || is(kVersionRegister, 2u) ||
           is(kFrameRegister, 2u) || is(kMoreFingers, 2u) || is(kAcknowledge, 3u);
}
inline constexpr bool check_code_valid(const uint8_t (&reply)[4]) noexcept {
    return reply[2] == 0xCAu && reply[3] == 0xCAu;
}

struct Touch {
    bool down;
    uint8_t finger;
    Vector at; /* the panel's pixels */
};

/* The fingers that are down, in the chip's order. */
struct Touches {
    uint32_t count;
    Touch finger[kMaxFingers];

    constexpr const Touch *find(uint8_t number) const noexcept {
        for (uint32_t i = 0u; i < count; ++i)
            if (finger[i].finger == number) return &finger[i];
        return nullptr;
    }
    constexpr Touch of(uint8_t number) const noexcept {
        const Touch *t = find(number);
        return t ? *t : Touch{};
    }
    constexpr Touch first() const noexcept { return count != 0u ? finger[0] : Touch{}; }
};

/* The bytes that a frame has, from its first seven. */
inline constexpr uint32_t frame_bytes(const uint8_t *f) noexcept {
    const uint32_t fingers = f[5] & 0x7Fu;
    return fingers <= 1u || fingers > kMaxFingers ? kFrameBytes : 5u * fingers + 3u;
}

/* False: nothing new, or not a whole frame. */
inline constexpr bool decode_frame(const uint8_t *f, uint32_t bytes, Touches &out) noexcept {
    constexpr uint32_t kDown = 3u;
    if (bytes < kFrameBytes || f[6] != 0xABu || f[0] == 0xABu) return false;
    const uint32_t fingers = f[5] & 0x7Fu, length = frame_bytes(f);
    if (fingers > kMaxFingers || bytes < length || f[length - 1u] != 0xABu) return false;
    Touches now = {};
    for (uint32_t i = 0u; i < fingers; ++i) {
        const uint8_t *p = i == 0u ? f : f + 5u * i + 2u;
        const int32_t x = p[1] << 4 | p[3] >> 4, y = p[2] << 4 | (p[3] & 0xF);
        if (x >= kPanelWidth || y >= kPanelHeight) return false;
        const uint8_t number = p[0] >> 4;
        if ((p[0] >> 1 & 7u) == kDown && !now.find(number))
            now.finger[now.count++] = {true, number, {kPanelWidth - 1 - x, y}};
    }
    out = now;
    return true;
}

inline constexpr bool far(Vector a, Vector b, int32_t pixels) noexcept {
    const int32_t dx = a.x - b.x, dy = a.y - b.y;
    return dx * dx + dy * dy > pixels * pixels;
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
 * digitizer pressed. With `patient`, a movement presses no sooner than kLandMs after the finger landed, because a second
 * finger may be about to land; nothing of the movement is lost.
 *
 * macOS counts two clicks as a double click only if they are nearly at the same place, as those of a mouse are. A fingertip
 * lands up to 4 mm beside its last tap, so a tap soon after another and near it clicks where that one did. A drag still
 * begins where the finger landed. */
class Finger {
  public:
    static constexpr uint32_t kHoldMs = 600u, kClickMs = 30u, kLiftMs = 16u, kLandMs = 60u;
    static constexpr int32_t kStill = 14; /* pixels, about 1 mm */
    static constexpr uint32_t kAgainMs =
        400u; /* from a click to the next landing; macOS allows 500 between clicks */
    static constexpr int32_t kNear = 75; /* pixels, 5.8 mm */

    explicit constexpr Finger(uint32_t quarters = 0u, bool patient = false) noexcept
        : quarters_(quarters), patient_(patient) {}

    /* Call with every frame, and at least every few hundredths of a second in between. `touch` is the last one. */
    TouchReport update(uint32_t now_ms, const Touch &touch) noexcept {
        const bool other = touch.down && state_ != State::Up && touch.finger != finger_;
        if (touch.down && !other) last_ = touch.at;
        switch (state_) {
        case State::Up:
            if (!touch.down) break;
            start_ = at_ = last_ = touch.at;
            tapped_ = tapped_ && now_ms - tap_ms_ <= kAgainMs && !far(start_, tap_, kNear);
            if (tapped_) at_ = tap_;
            finger_ = touch.finger;
            since_ = now_ms;
            state_ = State::Waiting;
            break;
        case State::Waiting:
            if (far(last_, start_, kStill)) { /* no tap */
                at_ = start_;
                tapped_ = false;
            }
            if ((!touch.down || other) && !far(last_, start_, kStill)) {
                since_ = tap_ms_ = now_ms;
                tap_ = at_;
                tapped_ = true;
                state_ = State::Clicking;
            } else if (!touch.down || other ||
                       (far(last_, start_, kStill) && (!patient_ || now_ms - since_ >= kLandMs))) {
                state_ = State::Pressing; /* pressed at the start first, then it follows */
            } else if (now_ms - since_ >= kHoldMs) {
                at_ = start_;
                tapped_ = false;
                state_ = State::Secondary;
            }
            break;
        case State::Pressing:
        case State::Dragging:
        case State::Secondary:
            if ((!touch.down || other) && state_ != State::Pressing) {
                lift(now_ms);
            } else if (state_ != State::Secondary) {
                state_ = State::Dragging;
                at_ = last_; /* also the end of a movement that was over at once */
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
        tapped_ = false;
        if (state_ == State::Waiting)
            state_ = State::Up;
        else if (state_ != State::Up && state_ != State::Lifting)
            lift(now_ms);
        return report();
    }
    bool busy() const noexcept { return state_ != State::Up; }
    /* Nothing has been pressed that another finger could spoil. */
    bool may_yield() const noexcept { return state_ == State::Up || state_ == State::Waiting; }
    uint8_t number() const noexcept { return finger_; }
    /* While it is up: where the pointer is, because someone else has moved it. */
    void put(Vector at) noexcept { at_ = at; }

  private:
    enum class State : uint8_t { Up, Waiting, Pressing, Dragging, Secondary, Clicking, Lifting };

    void lift(uint32_t now_ms) noexcept {
        since_ = now_ms;
        state_ = State::Lifting;
    }
    TouchReport report() const noexcept {
        uint8_t bits = state_ == State::Up ? 0u : kInRange;
        if (state_ == State::Pressing || state_ == State::Dragging || state_ == State::Clicking)
            bits |= kPressed;
        if (state_ == State::Secondary) bits |= kSecondary;
        return touch_report(bits, at_, quarters_);
    }

    uint32_t quarters_, since_ = 0u, tap_ms_ = 0u;
    bool patient_, tapped_ = false;
    Vector start_ = {}, at_ = {}, last_ = {}, tap_ = {}; /* tap_: where the last click was */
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
