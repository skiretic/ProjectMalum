// SPDX-License-Identifier: MIT
#pragma once
/* Pure, host-testable parts of the touchscreen's second HID device: a trackpad for two and more fingers.
 *
 * macOS makes scrolling with momentum, pinching, turning and swipes itself, from the finger frames of a trackpad. Its
 * trackpad driver takes any HID device of the right usage and transport, asks it for the few reports of property() and
 * hands the frames to the window server's plug-in for touch, which makes the gestures. The kernel passes more kinds of
 * frames on than that plug-in reads, and it drops the others without a word: 0x28 is one of those. Number 0x31 is the
 * simplest that it reads:
 *   byte 0: 0x31; 1: button (0), time in ms (7:3); 2 and 3: time
 *   then 9 bytes a finger: x and y, 13 bits each, signed, 0.02 mm, y up and 50 mm less; in the rest of byte 3 which finger
 *   of the hand (4:2) and the stage (7:5); the long and the short axis of the contact; its strength; its force; the
 *   finger's place in the frames (3:0) and its angle (7:5)
 *
 * One finger stays with the mouse of mt6893_touch_proto.hpp. Hand decides which of the two devices gets the touch.
 *
 * The format was found in Apple's kernel and in MultitouchSupport. No code taken. */

#include "mt6893_touch_proto.hpp"

namespace malum::mt6893_touch {

inline constexpr uint8_t kTrackpadFrameReport = 0x31u;
inline constexpr uint32_t kFrameHead = 4u, kFingerBytes = 9u,
                          kTrackpadFrameBytes = kFrameHead + kMaxFingers * kFingerBytes;

/* The mouse at the beginning is what macOS's driver attaches to; its report is never sent. */
inline constexpr uint8_t kTrackpadDescriptor[] = {
    0x05, 0x01, 0x09, 0x02, 0xA1, 0x01, 0x85,
    0x02, 0x09, 0x01, 0xA1, 0x00, /* Mouse, report 2, Pointer */
    0x05, 0x09, 0x19, 0x01, 0x29, 0x01, 0x15,
    0x00, 0x25, 0x01, /*     button 1 */
    0x75, 0x01, 0x95, 0x01, 0x81, 0x02, 0x95,
    0x07, 0x81, 0x03, /*     7 bits unused */
    0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x15,
    0x81, 0x25, 0x7F,                                         /*     X, Y */
    0x75, 0x08, 0x95, 0x02, 0x81, 0x06, 0xC0,                 /*     relative */
    0x06, 0x00, 0xFF, 0x09, 0x01, 0x85, kTrackpadFrameReport, /*   the vendor's own */
    0x15, 0x00, 0x26, 0xFF, 0x00, 0x95, kTrackpadFrameBytes - 1u,
    0x81, 0x02, 0xC0,
};

/* --- The surface ------------------------------------------------------------------------------------------------- */

/* Picture pixels to 0.01 mm: 326 pixels an inch. */
inline constexpr int32_t to_length(int32_t pixels) noexcept {
    return pixels * 78 / 10;
}
struct Surface {
    int32_t width, height; /* 0.01 mm; x counts from the middle, y from the lower edge */
};
inline constexpr Surface surface(uint32_t quarters) noexcept {
    const Vector size = picture_size(quarters);
    return {to_length(size.x), to_length(size.y)};
}

/* What macOS's driver asks for when it starts. The number of bytes, with the report number in front; 0: no such report. */
inline constexpr uint32_t kPropertyBytes = 17u;
inline constexpr uint32_t property(uint8_t report, uint32_t quarters,
                                   uint8_t (&out)[kPropertyBytes]) noexcept {
    constexpr uint8_t kRows = 12u, kColumns = 20u; /* made up: the chip does not tell its grid */
    const Surface s = surface(quarters);
    uint32_t n = 0u;
    const auto put = [&](uint32_t value, uint32_t bytes) {
        for (uint32_t i = 0u; i < bytes; ++i)
            out[n++] = static_cast<uint8_t>(value >> (8u * i));
    };
    put(report, 1u);
    switch (report) {
    case 0x7Fu: /* errors since the start */
        put(0u, 4u);
        break;
    case 0xD0u: /* one region that feels fingers: kind, rows from, count, step, columns from, count, unused */
        put(1u, 1u);
        put(1u, 1u);
        put(0u, 1u);
        put(kRows, 1u);
        put(1u, 1u);
        put(0u, 1u);
        put(kColumns, 1u);
        put(0u, 1u);
        break;
    case 0xD1u: /* family */
        put(1u, 1u);
        break;
    case 0xD3u: /* little-endian, grid, version */
        put(1u, 1u);
        put(kRows, 1u);
        put(kColumns, 1u);
        put(0x0001u, 2u);
        break;
    case 0xD9u: /* size and edges */
        put(static_cast<uint32_t>(s.width), 4u);
        put(static_cast<uint32_t>(s.height), 4u);
        put(static_cast<uint32_t>(-s.width / 2), 2u);
        put(0u, 2u);
        put(static_cast<uint32_t>(s.width / 2), 2u);
        put(static_cast<uint32_t>(s.height), 2u);
        break;
    default:
        return 0u;
    }
    return n;
}

/* --- Frames ------------------------------------------------------------------------------------------------------ */

struct TrackpadFrame {
    uint32_t bytes; /* 0: nothing to send */
    uint8_t data[kTrackpadFrameBytes];
};

enum Stage : uint8_t { kFree = 0u, kLands = 3u, kTouches = 4u, kLeaves = 5u, kGone = 7u };

inline constexpr void put_finger(uint8_t *out, uint32_t slot, Stage stage, Vector panel,
                                 uint32_t quarters) noexcept {
    constexpr uint8_t kLong = 110u, kShort = 100u; /* a fingertip of about 8 by 7 mm */
    constexpr uint8_t kStrength = 20u, kUpright = 4u;
    const Vector size = picture_size(quarters), p = place(panel, quarters);
    const uint32_t x = static_cast<uint32_t>(to_length(2 * p.x - (size.x - 1)) / 4);
    const uint32_t y = static_cast<uint32_t>((to_length(size.y - 1 - p.y) - 5000) / 2);
    const bool down = stage == kLands || stage == kTouches;
    /* The index finger first and the thumb last: a thumb is left out of gestures. */
    const uint32_t finger = slot + 1u == kMaxFingers ? 1u : slot + 2u;
    out[0] = static_cast<uint8_t>(x);
    out[1] = static_cast<uint8_t>((x >> 8 & 0x1Fu) | y << 5);
    out[2] = static_cast<uint8_t>(y >> 3);
    out[3] = static_cast<uint8_t>((y >> 11 & 3u) | finger << 2 | static_cast<uint32_t>(stage) << 5);
    out[4] = down ? kLong : 0u;
    out[5] = down ? kShort : 0u;
    out[6] = down ? kStrength : 0u;
    out[7] = 0u; /* the panel measures no force */
    out[8] = static_cast<uint8_t>((slot + 1u) | kUpright << 5);
}

/* The fingers of one gesture, each in the same place of the frames from its landing to its leaving. */
class Contacts {
  public:
    explicit constexpr Contacts(uint32_t quarters) noexcept : quarters_(quarters) {}

    /* The next frame. A finger that has left is reported twice more. */
    TrackpadFrame next(uint32_t now_ms, const Touches &touches) noexcept {
        for (Contact &c : contacts_) {
            if (c.stage == kFree) continue;
            const Touch *t = touches.find(c.finger);
            if (c.stage == kGone || (c.stage == kLeaves && t)) {
                c.stage =
                    c.stage == kGone ? kFree : kGone; /* the same number again is a new touch, afterwards */
            } else if (t) {
                c.at = t->at;
                c.stage = kTouches;
            } else {
                c.stage = c.stage == kLeaves ? kGone : kLeaves;
            }
        }
        for (uint32_t i = 0u; i < touches.count; ++i)
            if (!holds(touches.finger[i].finger)) land(touches.finger[i]);
        TrackpadFrame f = {kFrameHead, {}};
        f.data[0] = kTrackpadFrameReport;
        f.data[1] = static_cast<uint8_t>(now_ms << 3);
        f.data[2] = static_cast<uint8_t>(now_ms >> 5);
        f.data[3] = static_cast<uint8_t>(now_ms >> 13);
        for (uint32_t i = 0u; i < kMaxFingers; ++i) {
            const Contact &c = contacts_[i];
            if (c.stage == kFree) continue;
            put_finger(f.data + f.bytes, i, c.stage, c.at, quarters_);
            f.bytes += kFingerBytes;
        }
        return f;
    }

  private:
    struct Contact {
        Stage stage;
        uint8_t finger;
        Vector at;
    };
    bool holds(uint8_t finger) const noexcept {
        for (const Contact &c : contacts_)
            if (c.stage != kFree && c.finger == finger) return true;
        return false;
    }
    void land(const Touch &t) noexcept {
        for (Contact &c : contacts_)
            if (c.stage == kFree) {
                c = {kLands, t.finger, t.at};
                return;
            }
    }

    uint32_t quarters_;
    Contact contacts_[kMaxFingers] = {};
};

/* --- One finger or several ----------------------------------------------------------------------------------------- */

/* One finger is the mouse, as ever. When a second one lands before the first has begun to drag, the pointer goes to their
 * middle, where macOS will scroll, and the trackpad has the fingers until fewer than two are left. The mouse gets no finger
 * then before all are up. Fingers that land during a drag change nothing. Two that are lifted without having moved are a
 * secondary click, by the mouse: macOS's own is off unless "tap to click" is on, and never sees these. */
class Hand {
  public:
    static constexpr uint32_t kTapMs = 250u, kRepeatMs = 16u;
    static constexpr int32_t kStill =
        8; /* pixels, about 0.6 mm: two fingers only begin a gesture beyond it */

    constexpr Hand(uint32_t quarters, bool trackpad) noexcept
        : quarters_(quarters), trackpad_(trackpad), finger_(quarters, trackpad), contacts_(quarters) {}

    /* Call every few milliseconds. `fresh`: the chip has sent these touches since the last call. */
    TouchReport update(uint32_t now_ms, const Touches &touches, bool fresh) noexcept {
        frame_.bytes = 0u;
        if (!trackpad_) return finger_.update(now_ms, touches.first());
        const bool several = touches.count >= 2u;
        switch (state_) {
        case State::One:
            if (several && finger_.may_yield()) {
                (void)finger_.release(now_ms);
                begin(now_ms, touches);
                break;
            }
            /* A finger that stays behind after a drag is not the next touch. */
            if (several) ignore_ = true;
            if (touches.count == 0u) ignore_ = false;
            if (ignore_)
                return finger_.update(now_ms, finger_.busy() ? touches.of(finger_.number()) : Touch{});
            return finger_.update(now_ms, touches.first());
        case State::Resting:
            most_ = touches.count > most_ ? touches.count : most_;
            if (!several) {
                since_ = now_ms;
                state_ = State::Clicking;
            } else if (most_ > 2u || now_ms - since_ >= kTapMs || moved(touches)) {
                /* From where they landed, so that the way so far counts. */
                send(now_ms, start_);
                state_ = State::Moving;
            }
            break;
        case State::Moving:
            if (!several) {
                state_ = State::Leaving;
                send(now_ms, Touches{});
            } else if (fresh || now_ms - sent_ >= kRepeatMs) {
                send(now_ms, touches);
            }
            break;
        case State::Leaving:
            send(now_ms, Touches{});
            if (frame_.bytes == kFrameHead) state_ = State::Over;
            break;
        case State::Clicking:
            if (now_ms - since_ >= Finger::kClickMs) state_ = State::Over;
            break;
        case State::Over:
            if (several)
                begin(now_ms, touches);
            else if (touches.count == 0u)
                state_ = State::One;
            break;
        }
        const uint8_t bits = state_ == State::One        ? 0u
                             : state_ == State::Clicking ? kInRange | kSecondary
                                                         : kInRange;
        return touch_report(bits, middle_, quarters_);
    }

    /* The chip went silent: everything up, and no click. */
    TouchReport release(uint32_t now_ms) noexcept {
        if (state_ == State::Resting) state_ = State::Over;
        if (state_ != State::One) return update(now_ms, Touches{}, true);
        frame_.bytes = 0u;
        ignore_ = false;
        return finger_.release(now_ms);
    }

    /* For the trackpad, after each update. */
    const TrackpadFrame &frame() const noexcept { return frame_; }

  private:
    enum class State : uint8_t { One, Resting, Moving, Leaving, Clicking, Over };

    void begin(uint32_t now_ms, const Touches &touches) noexcept {
        start_ = touches;
        since_ = now_ms;
        most_ = touches.count;
        state_ = State::Resting;
        middle_ = {};
        for (uint32_t i = 0u; i < touches.count; ++i) {
            middle_.x += touches.finger[i].at.x;
            middle_.y += touches.finger[i].at.y;
        }
        middle_.x /= static_cast<int32_t>(touches.count);
        middle_.y /= static_cast<int32_t>(touches.count);
        finger_.put(middle_);
    }
    bool moved(const Touches &touches) const noexcept {
        for (uint32_t i = 0u; i < start_.count; ++i) {
            const Touch *t = touches.find(start_.finger[i].finger);
            if (!t || far(t->at, start_.finger[i].at, kStill)) return true;
        }
        return false;
    }
    void send(uint32_t now_ms, const Touches &touches) noexcept {
        frame_ = contacts_.next(now_ms, touches);
        sent_ = now_ms;
    }

    uint32_t quarters_;
    bool trackpad_, ignore_ = false;
    State state_ = State::One;
    Finger finger_;
    Contacts contacts_;
    Touches start_ = {};
    Vector middle_ = {};
    uint32_t since_ = 0u, sent_ = 0u, most_ = 0u;
    TrackpadFrame frame_ = {};
};

} // namespace malum::mt6893_touch
