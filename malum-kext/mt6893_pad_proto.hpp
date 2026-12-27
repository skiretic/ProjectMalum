#pragma once
/* Pure, host-testable parts of the Retroid Pocket 4 Pro's gamepad (mt6893_pad.cpp): the UART's bit rate, the frames
 * of the pad's microcontroller, and what its controls do in macOS.
 *
 * Frames, both ways, 115200 baud 8N1:
 *   A5 D3 5A 3D, sequence, command, length (u16 LE), payload, XOR of everything between the magic and itself
 * From the pad: command 2, 14 bytes: 16 buttons (u16 BE), then L2, R2, left X, left Y, right X, right Y (s16 LE).
 *   Triggers rest near 1800 and fall when pulled. Sticks rest within about 90 of 0, reach about +-1300, and count
 *   up to the LEFT and UPWARDS. About 123 frames a second.
 * Command 1, first payload byte: 1 "ready", repeated until the pad is set up; 6 asks for a 2; 7 asks for the screen
 *   state. To the pad, also command 1: 5 1 (u32 BE 5) (u32 BE 4) sets up the reports, 7 1 says the screen is on.
 */

#include <stddef.h>
#include <stdint.h>

namespace malum::mt6893_pad {

/* 26 MHz / 115200 = 225.7 clocks a bit: 225, and one more in 7 of a frame's 10 bits (the bits set in kExtraClocks). */
inline constexpr uint32_t kClockHz = 26000000u, kBaud = 115200u;
inline constexpr uint32_t kClocksPerBit = kClockHz / kBaud;
inline constexpr uint32_t kExtraClocks = 0x177u;

/* --- Frames --------------------------------------------------------------------------------------------------- */

inline constexpr uint8_t kMagic[4] = {0xA5u, 0xD3u, 0x5Au, 0x3Du};
inline constexpr uint32_t kHeaderBytes = 8u;
inline constexpr uint32_t kOverhead = kHeaderBytes + 1u;
inline constexpr uint32_t kMaxPayload = 80u; /* the longest one known is a version text of up to 65 bytes */
inline constexpr uint8_t kCommandControl = 1u, kCommandInput = 2u;
inline constexpr uint32_t kInputBytes = 14u;

struct Frame {
    uint8_t sequence, command;
    uint32_t length;
    uint8_t payload[kMaxPayload];
};

struct ParserStats {
    uint32_t frames, bad_checksum, bad_length, spliced;
    uint32_t skipped; /* bytes outside of frames */
};

/* Feed bytes with push(), then call next() until it returns false.
 *
 * The one-byte XOR is weak: a frame that lost bytes is completed with the start of the next one, and passes once in
 * 256 times, with its trigger bytes read as buttons. Such a splice always has the next frame's magic inside it or
 * across its end, so it is recognised by that, not by its contents. If the last bytes of a frame could be the start
 * of a magic, next() waits for the bytes behind them. */
class FrameParser {
  public:
    void reset() noexcept { length_ = 0u; }

    void push(uint8_t byte) noexcept {
        if (length_ == sizeof(bytes_)) drop(1u); /* only if next() was not called */
        bytes_[length_++] = byte;
    }

    bool next(Frame &frame) noexcept {
        for (;;) {
            uint32_t skip = 0u;
            while (skip < length_ && !magic_at(skip))
                ++skip;
            stats_.skipped += skip;
            drop(skip);
            if (length_ < kHeaderBytes) return false;
            const uint32_t payload = bytes_[6] | static_cast<uint32_t>(bytes_[7]) << 8;
            if (payload > kMaxPayload) {
                ++stats_.bad_length;
                resync();
                continue;
            }
            const uint32_t total = payload + kOverhead;
            /* A whole magic inside, or one that starts inside and ends behind the frame. */
            uint32_t splice = 0u;
            bool undecided = false;
            for (uint32_t i = sizeof(kMagic); i < total && i < length_ && splice == 0u; ++i) {
                if (!magic_at(i)) continue;
                if (i + sizeof(kMagic) <= length_)
                    splice = i;
                else
                    undecided = true;
            }
            if (splice != 0u) {
                ++stats_.spliced;
                stats_.skipped += splice;
                drop(splice);
                continue;
            }
            if (length_ < total) return false;
            uint8_t sum = 0u;
            for (uint32_t i = sizeof(kMagic); i < total; ++i)
                sum ^= bytes_[i];
            if (sum != 0u) {
                ++stats_.bad_checksum;
                resync();
                continue;
            }
            if (undecided) return false;
            frame.sequence = bytes_[4];
            frame.command = bytes_[5];
            frame.length = payload;
            for (uint32_t i = 0u; i < payload; ++i)
                frame.payload[i] = bytes_[kHeaderBytes + i];
            drop(total);
            ++stats_.frames;
            return true;
        }
    }

    const ParserStats &stats() const noexcept { return stats_; }

  private:
    /* The magic, or as much of it as has arrived. */
    bool magic_at(uint32_t at) const noexcept {
        for (uint32_t i = 0u; i < sizeof(kMagic) && at + i < length_; ++i)
            if (bytes_[at + i] != kMagic[i]) return false;
        return true;
    }
    void resync() noexcept {
        ++stats_.skipped;
        drop(1u);
    }
    void drop(uint32_t count) noexcept {
        length_ -= count;
        for (uint32_t i = 0u; i < length_; ++i)
            bytes_[i] = bytes_[count + i];
    }

    uint8_t bytes_[kMaxPayload + kOverhead + sizeof(kMagic)] = {};
    uint32_t length_ = 0u;
    ParserStats stats_ = {};
};

/* A command for the pad. Returns the frame's size, 0 if it does not fit. */
inline constexpr uint32_t build_command(uint8_t sequence, const uint8_t *payload, uint32_t length,
                                        uint8_t *out, uint32_t capacity) noexcept {
    if (length > kMaxPayload || length + kOverhead > capacity) return 0u;
    const uint8_t head[4] = {sequence, kCommandControl, static_cast<uint8_t>(length), 0u};
    uint8_t sum = 0u;
    uint32_t at = 0u;
    for (const uint8_t byte : kMagic)
        out[at++] = byte;
    for (const uint8_t byte : head) {
        out[at++] = byte;
        sum ^= byte;
    }
    for (uint32_t i = 0u; i < length; ++i) {
        out[at++] = payload[i];
        sum ^= payload[i];
    }
    out[at++] = sum;
    return at;
}

inline constexpr uint8_t kSetUpReports[] = {5u, 1u, 0u, 0u, 0u, 5u, 0u, 0u, 0u, 4u};
inline constexpr uint8_t kScreenOn[] = {7u, 1u};
inline constexpr uint8_t kAcknowledge[] = {2u};
enum ControlCode : uint8_t { kReady = 1u, kFlashSize = 6u, kScreenQuestion = 7u };

struct Report {
    uint16_t buttons;
    int32_t l2, r2, left_x, left_y, right_x, right_y; /* as sent */
};

inline constexpr int32_t kStickLimit = 1600, kTriggerLimit = 2200;

/* False: not an input report, or values that the hardware does not produce. */
inline constexpr bool decode_report(const Frame &frame, Report &out) noexcept {
    if (frame.command != kCommandInput || frame.length != kInputBytes) return false;
    const auto axis = [&](uint32_t i) {
        const uint32_t raw = frame.payload[2u + 2u * i] | static_cast<uint32_t>(frame.payload[3u + 2u * i])
                                                              << 8;
        return static_cast<int32_t>(static_cast<int16_t>(raw));
    };
    const auto stick = [](int32_t v) { return v >= -kStickLimit && v <= kStickLimit; };
    const auto trigger = [](int32_t v) { return v >= 0 && v <= kTriggerLimit; };
    const Report r = {static_cast<uint16_t>(frame.payload[0] << 8 | frame.payload[1]),
                      axis(0u),
                      axis(1u),
                      axis(2u),
                      axis(3u),
                      axis(4u),
                      axis(5u)};
    if (!trigger(r.l2) || !trigger(r.r2) || !stick(r.left_x) || !stick(r.left_y) || !stick(r.right_x) ||
        !stick(r.right_y))
        return false;
    out = r;
    return true;
}

/* --- What the controls do ------------------------------------------------------------------------------------- */

enum class Action : uint8_t { Key, Modifier, Click, Arrow };
enum Direction : uint8_t { kUp, kRight, kDown, kLeft }; /* clockwise, so that turning is an addition */

struct Control {
    const char *name;
    uint32_t bit; /* of the report's buttons, or kL2, kR2 */
    Action action;
    uint8_t value; /* HID keyboard usage, modifier bit, mouse button bit, Direction */
};
inline constexpr uint32_t kL2 = 16u, kR2 = 17u;

/* THE MAPPING. The sticks are below: the left one moves the pointer, the right one scrolls.
 * Not used: Back (bit 7), Home (6) and pressing the sticks (5 right, 4 left). */
// clang-format off
inline constexpr Control kControls[] = {
    {"A",      14u, Action::Key,      0x28u},    /* Return */
    {"B",      15u, Action::Key,      0x29u},    /* Escape */
    {"X",      12u, Action::Key,      0x2Cu},    /* Space */
    {"Y",      13u, Action::Key,      0x2Bu},    /* Tab */
    {"Up",      8u, Action::Arrow,    kUp},      /* arrow keys */
    {"Right",  11u, Action::Arrow,    kRight},
    {"Down",    9u, Action::Arrow,    kDown},
    {"Left",   10u, Action::Arrow,    kLeft},
    {"R1",      1u, Action::Click,    1u << 0},  /* left click */
    {"R2",     kR2, Action::Click,    1u << 0},
    {"L1",      0u, Action::Click,    1u << 1},  /* right click */
    {"L2",     kL2, Action::Click,    1u << 1},
    {"Select",  2u, Action::Modifier, 1u << 1},  /* Shift */
    {"Start",   3u, Action::Modifier, 1u << 3},  /* Command: with X for Spotlight, with Y to switch apps */
};
// clang-format on
inline constexpr uint8_t kArrowUsage[4] = {0x52u, 0x4Fu, 0x51u, 0x50u}; /* by Direction */

/* A trigger counts as pulled from half way, and until it is most of the way back. */
inline constexpr int32_t kTriggerPull = 1150, kTriggerRelease = 1400;

struct StickTuning {
    int32_t dead_zone, full;   /* distance from the centre */
    uint32_t units_per_second; /* at the edge */
};
inline constexpr StickTuning kPointer = {160, 1200, 900u};
inline constexpr StickTuning kScroll = {240, 1200, 25u}; /* this stick rests less exactly */

struct Vector {
    int32_t x, y; /* right and down are positive */
};

/* ORIENTATION, the one place for it. The setting is the angle by which someone who holds the device in landscape,
 * A/B/X/Y on the right, would have to turn it clockwise to see the picture upright.
 *   0: the picture is upright in landscape. It does not matter who turned it, a display driver or macOS itself: macOS
 *      applies mouse movements and arrow keys to the picture as the user sees it.
 *   90: nobody turned it. The panel's own picture is portrait, with its bottom at A/B/X/Y.
 * In every case the pointer moves towards the side of the device that the stick is pushed to. */
inline constexpr bool quarter_turns(int degrees, uint32_t &quarters) noexcept {
    if (degrees < 0 || degrees >= 360 || degrees % 90 != 0) return false;
    quarters = static_cast<uint32_t>(degrees / 90);
    return true;
}
/* From the device's directions to the picture's. */
inline constexpr Vector turn(Vector v, uint32_t quarters) noexcept {
    for (uint32_t i = 0u; i < quarters; ++i)
        v = {-v.y, v.x};
    return v;
}
inline constexpr uint32_t turn(uint32_t direction, uint32_t quarters) noexcept {
    return (direction + quarters) % 4u;
}

inline constexpr uint32_t square_root(uint32_t v) noexcept {
    uint32_t root = 0u;
    for (uint32_t bit = 1u << 30; bit != 0u; bit >>= 2) {
        if (v >= root + bit) {
            v -= root + bit;
            root = (root >> 1) + bit;
        } else {
            root >>= 1;
        }
    }
    return root;
}

/* Speed in thousandths of a unit a second. Nothing inside the round dead zone; behind it a quarter linear and three
 * quarters square, so that small movements are exact and the edge is fast. */
inline constexpr Vector stick_speed(Vector stick, const StickTuning &t) noexcept {
    const int64_t distance = square_root(static_cast<uint32_t>(stick.x * stick.x + stick.y * stick.y));
    if (distance <= t.dead_zone) return {0, 0};
    const int64_t span = t.full - t.dead_zone;
    const int64_t travel = distance - t.dead_zone < span ? distance - t.dead_zone : span;
    const int64_t push = travel * 1024 / span;
    const int64_t speed = (push * 256 + push * push * 768 / 1024) / 1024 * t.units_per_second * 1000 / 1024;
    return {static_cast<int32_t>(speed * stick.x / distance),
            static_cast<int32_t>(speed * stick.y / distance)};
}

/* Whole units for the time since the last report; the rest is kept. */
struct Travel {
    int64_t x, y;

    Vector advance(Vector speed, uint32_t us) noexcept {
        if (speed.x == 0 && speed.y == 0) {
            x = y = 0;
            return {0, 0};
        }
        return {step(x, speed.x, us), step(y, speed.y, us)};
    }

  private:
    static int32_t step(int64_t &rest, int32_t speed, uint32_t us) noexcept {
        constexpr int64_t kUnit = 1000000000;
        rest += static_cast<int64_t>(speed) * us;
        const int64_t whole = rest / kUnit;
        rest -= whole * kUnit;
        return static_cast<int32_t>(whole < -127 ? -127 : whole > 127 ? 127 : whole);
    }
};

/* --- HID reports ------------------------------------------------------------------------------------------------ */

inline constexpr uint32_t count_keys() noexcept {
    uint32_t n = 0u;
    for (const Control &c : kControls)
        n += c.action == Action::Key || c.action == Action::Arrow;
    return n;
}
inline constexpr uint32_t kKeySlots = 8u;
static_assert(count_keys() <= kKeySlots, "every mapped key needs a place in the report");

struct MouseReport {
    uint8_t buttons;
    int8_t x, y, wheel, pan;
};
struct KeyboardReport {
    uint8_t modifiers, reserved, keys[kKeySlots];
};
static_assert(sizeof(MouseReport) == 5u && sizeof(KeyboardReport) == 2u + kKeySlots);

inline constexpr uint8_t kMouseDescriptor[] = {
    0x05, 0x01, 0x09, 0x02, 0xA1, 0x01,             /* Generic Desktop, Mouse, application */
    0x09, 0x01, 0xA1, 0x00,                         /*   Pointer, physical */
    0x05, 0x09, 0x19, 0x01, 0x29, 0x03, 0x15, 0x00, /*     buttons 1 to 3 */
    0x25, 0x01, 0x95, 0x03, 0x75, 0x01, 0x81, 0x02, /*     one bit each */
    0x95, 0x01, 0x75, 0x05, 0x81, 0x03,             /*     5 bits unused */
    0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x09, 0x38, /*     X, Y, wheel */
    0x15, 0x81, 0x25, 0x7F, 0x75, 0x08, 0x95, 0x03, /*     -127 to 127, a byte each */
    0x81, 0x06,                                     /*     relative */
    0x05, 0x0C, 0x0A, 0x38, 0x02,                   /*     Consumer, AC Pan */
    0x95, 0x01, 0x81, 0x06,                         /*     one byte, relative */
    0xC0, 0xC0,
};
inline constexpr uint8_t kKeyboardDescriptor[] = {
    0x05, 0x01,      0x09, 0x06, 0xA1, 0x01,             /* Generic Desktop, Keyboard, application */
    0x05, 0x07,      0x19, 0xE0, 0x29, 0xE7, 0x15, 0x00, /*   the 8 modifier keys */
    0x25, 0x01,      0x75, 0x01, 0x95, 0x08, 0x81, 0x02, /*   one bit each */
    0x95, 0x01,      0x75, 0x08, 0x81, 0x03,             /*   a byte unused */
    0x19, 0x00,      0x29, 0x65, 0x15, 0x00, 0x25, 0x65, /*   usages 0 to 0x65 */
    0x95, kKeySlots, 0x75, 0x08, 0x81, 0x00,             /*   as a list */
    0xC0,
};

/* Turns the pad's reports into HID reports. */
class Mapper {
  public:
    explicit constexpr Mapper(uint32_t quarters = 0u) noexcept : quarters_(quarters) {}

    /* `us` since the last report. A button changes only when two reports in a row agree. */
    void update(const Report &r, uint32_t us) noexcept {
        uint32_t seen = r.buttons;
        seen |= pulled(r.l2, kL2) | pulled(r.r2, kR2);
        const uint32_t agreed = ~(seen ^ last_seen_);
        held_ = (held_ & ~agreed) | (seen & agreed);
        last_seen_ = seen;

        if (us > kLongestStepUs) us = kLongestStepUs;
        /* The sticks count up to the left and upwards. */
        const Vector move =
            pointer_.advance(turn(stick_speed({-r.left_x, -r.left_y}, kPointer), quarters_), us);
        const Vector scroll =
            scroll_.advance(turn(stick_speed({-r.right_x, -r.right_y}, kScroll), quarters_), us);
        write(move, scroll);
    }

    /* Nothing is held any more: the pad went silent. */
    void release() noexcept {
        held_ = last_seen_ = 0u;
        pointer_ = scroll_ = {};
        write({0, 0}, {0, 0});
    }

    uint32_t held() const noexcept { return held_; }
    const MouseReport &mouse() const noexcept { return mouse_; }
    const KeyboardReport &keyboard() const noexcept { return keyboard_; }

  private:
    static constexpr uint32_t kLongestStepUs = 50000u;

    uint32_t pulled(int32_t value, uint32_t bit) const noexcept {
        const bool was = (last_seen_ >> bit & 1u) != 0u;
        return static_cast<uint32_t>(value < (was ? kTriggerRelease : kTriggerPull)) << bit;
    }

    void write(Vector move, Vector scroll) noexcept {
        mouse_ = {0u, static_cast<int8_t>(move.x), static_cast<int8_t>(move.y),
                  static_cast<int8_t>(-scroll.y),
                  static_cast<int8_t>(scroll.x)}; /* a wheel counts up upwards */
        keyboard_ = {};
        uint32_t slot = 0u;
        for (const Control &c : kControls) {
            if ((held_ >> c.bit & 1u) == 0u) continue;
            switch (c.action) {
            case Action::Key:
                keyboard_.keys[slot++] = c.value;
                break;
            case Action::Arrow:
                keyboard_.keys[slot++] = kArrowUsage[turn(uint32_t{c.value}, quarters_)];
                break;
            case Action::Modifier:
                keyboard_.modifiers |= c.value;
                break;
            case Action::Click:
                mouse_.buttons |= c.value;
                break;
            }
        }
    }

    uint32_t quarters_;
    uint32_t held_ = 0u, last_seen_ = 0u;
    Travel pointer_ = {}, scroll_ = {};
    MouseReport mouse_ = {};
    KeyboardReport keyboard_ = {};
};

} // namespace malum::mt6893_pad
