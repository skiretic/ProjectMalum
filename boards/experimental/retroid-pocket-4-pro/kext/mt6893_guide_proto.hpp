// SPDX-License-Identifier: MIT
#pragma once
/* A hands-on input test that leads the user step by step on the panel: the steps, when one is done, and large
 * letters. Pure and host-testable; mt6893_guide.cpp prints and has the clock. */

#include <stddef.h>
#include <stdint.h>

namespace malum::mt6893_guide {

/* Everything counts up from the start, so that nothing is lost between two looks. */
struct Input {
    uint32_t keys;     /* key presses on the USB keyboard */
    uint8_t letter;    /* the last one, 'A' to 'Z', or 0 for another key */
    uint32_t presses;  /* of the pad's buttons */
    uint8_t button;    /* the last one: its bit in the pad's report */
    uint8_t arrow;     /* if it is on the D-pad, the HID usage that macOS got */
    uint32_t held;     /* all buttons that are down now */
    int32_t x, y;      /* pointer: right and down are positive */
    int32_t up, right; /* scrolling */
    uint32_t volume_presses;
    uint8_t volume; /* the last one's bit in the buttons' report */
    uint32_t
        lifts; /* times the finger let go of the primary button; where it was pressed and where it let go */
    int32_t from_x, from_y, to_x, to_y; /* 0 to kFull */
    uint32_t seconds;                   /* secondary clicks */
    bool operator==(const Input &) const = default;
};

enum class Kind : uint8_t { HandsOff, Any, Letter, Button, Arrow, Pointer, Scroll, Volume, Tap, Hold, Drag };
struct Step {
    const char *label; /* A to Z and spaces */
    Kind kind;
    uint8_t want; /* letter, button bit, HID usage, Way, or Place */
};
/* In the same order as kArrows. */
enum Way : uint8_t { kUp, kRight, kDown, kLeft, kNoWay };
enum Place : uint8_t { kTopLeft, kTopRight, kLowLeft, kLowRight, kMiddle, kElsewhere };
inline constexpr int32_t kFull = 32767;
inline constexpr uint8_t kArrows[4] = {0x52u, 0x4Fu, 0x51u, 0x50u};

inline constexpr uint32_t limit_ms(Kind kind) noexcept {
    return kind == Kind::HandsOff ? 10000u : kind == Kind::Any ? 60000u : 8000u;
}

/* The directions are those of the text on the panel. */
inline constexpr Step kSteps[] = {
    {"HANDS OFF", Kind::HandsOff, 0u},      {"ANY KEY", Kind::Any, 0u},
    {"KEY A", Kind::Letter, 'A'},           {"KEY B", Kind::Letter, 'B'},
    {"KEY C", Kind::Letter, 'C'},           {"KEY D", Kind::Letter, 'D'},
    {"KEY E", Kind::Letter, 'E'},           {"KEY F", Kind::Letter, 'F'},
    {"PAD A", Kind::Button, 14u},           {"PAD B", Kind::Button, 15u},
    {"PAD X", Kind::Button, 12u},           {"PAD Y", Kind::Button, 13u},
    {"PAD L ONE", Kind::Button, 0u},        {"PAD L TWO", Kind::Button, 16u},
    {"PAD R ONE", Kind::Button, 1u},        {"PAD R TWO", Kind::Button, 17u},
    {"PAD SELECT", Kind::Button, 2u},       {"PAD START", Kind::Button, 3u},
    {"CROSS UP", Kind::Arrow, kUp},         {"CROSS DOWN", Kind::Arrow, kDown},
    {"CROSS LEFT", Kind::Arrow, kLeft},     {"CROSS RIGHT", Kind::Arrow, kRight},
    {"L STICK UP", Kind::Pointer, kUp},     {"L STICK DOWN", Kind::Pointer, kDown},
    {"L STICK LEFT", Kind::Pointer, kLeft}, {"L STICK RIGHT", Kind::Pointer, kRight},
    {"R STICK UP", Kind::Scroll, kUp},      {"R STICK DOWN", Kind::Scroll, kDown},
    {"R STICK LEFT", Kind::Scroll, kLeft},  {"R STICK RIGHT", Kind::Scroll, kRight},
};
/* malum_input_guide=2 */
inline constexpr Step kTouchSteps[] = {
    {"HANDS OFF", Kind::HandsOff, 0u},        {"VOLUME UP", Kind::Volume, 1u},
    {"VOLUME DOWN", Kind::Volume, 2u},        {"TOUCH MIDDLE", Kind::Tap, kMiddle},
    {"TOUCH TOP LEFT", Kind::Tap, kTopLeft},  {"TOUCH TOP RIGHT", Kind::Tap, kTopRight},
    {"TOUCH LOW LEFT", Kind::Tap, kLowLeft},  {"TOUCH LOW RIGHT", Kind::Tap, kLowRight},
    {"HOLD MIDDLE", Kind::Hold, 0u},          {"DRAG UP", Kind::Drag, kUp},
    {"DRAG DOWN", Kind::Drag, kDown},         {"DRAG LEFT", Kind::Drag, kLeft},
    {"DRAG RIGHT", Kind::Drag, kRight},       {"CROSS UP", Kind::Arrow, kUp},
    {"CROSS DOWN", Kind::Arrow, kDown},       {"CROSS LEFT", Kind::Arrow, kLeft},
    {"CROSS RIGHT", Kind::Arrow, kRight},     {"L STICK UP", Kind::Pointer, kUp},
    {"L STICK DOWN", Kind::Pointer, kDown},   {"L STICK LEFT", Kind::Pointer, kLeft},
    {"L STICK RIGHT", Kind::Pointer, kRight}, {"R STICK UP", Kind::Scroll, kUp},
    {"R STICK DOWN", Kind::Scroll, kDown},    {"R STICK LEFT", Kind::Scroll, kLeft},
    {"R STICK RIGHT", Kind::Scroll, kRight},
};
template <uint32_t N> constexpr uint32_t count_of(const Step (&)[N]) noexcept {
    static_assert(N <= 32u);
    return N;
}

inline constexpr Place place_of(int32_t x, int32_t y) noexcept {
    constexpr int32_t kNear = kFull * 3 / 10; /* from the edge */
    const bool left = x <= kNear, right = x >= kFull - kNear, top = y <= kNear, low = y >= kFull - kNear;
    if (top && (left || right)) return left ? kTopLeft : kTopRight;
    if (low && (left || right)) return left ? kLowLeft : kLowRight;
    return left || right || top || low ? kElsewhere : kMiddle;
}

/* Far enough, and clearly in one direction. */
inline constexpr Way way(int32_t right, int32_t down, int32_t enough) noexcept {
    const int32_t h = right < 0 ? -right : right, v = down < 0 ? -down : down;
    if (h >= enough && h >= 2 * v) return right > 0 ? kRight : kLeft;
    if (v >= enough && v >= 2 * h) return down > 0 ? kDown : kUp;
    return kNoWay;
}

enum class Event : uint8_t { None, Show, Ok, Wrong, Missed };

class Guide {
  public:
    static constexpr uint32_t kQuietMs = 300u, kLongestQuietMs = 3000u;
    static constexpr uint32_t kMaxTold = 2u; /* a stick that is played with would fill the console */

    template <uint32_t N>
    explicit constexpr Guide(const Step (&steps)[N]) noexcept : steps_(steps), count_(count_of(steps)) {}

    /* Call every few hundredths of a second. After Show, step() is what to ask for; after Ok, Wrong and Missed, what
     * was asked for. */
    Event tick(uint32_t now_ms, const Input &in) noexcept {
        if (index_ >= count_) return Event::None;
        const bool moved = in != last_ || in.held != 0u;
        if (moved || !started_) quiet_since_ = now_ms;
        if (!started_) since_ = now_ms;
        started_ = true;
        last_ = in;
        if (!asking_) { /* until the last control is released */
            if (index_ != 0u && now_ms - quiet_since_ < kQuietMs && now_ms - since_ < kLongestQuietMs)
                return Event::None;
            asking_ = true;
            shown_ = index_;
            told_ = 0u;
            since_ = now_ms;
            base_ = in;
            return Event::Show;
        }
        const Step &s = step();
        const Verdict v = judge(s, in);
        if (v == Verdict::Right) {
            passed_ |= 1u << index_;
            return finish(Event::Ok, now_ms);
        }
        if (v == Verdict::Wrong) {
            base_ = in;
            wrong_ |= 1u << index_;
            if (told_ < kMaxTold) {
                ++told_;
                return Event::Wrong;
            }
        }
        if (now_ms - since_ < limit_ms(s.kind)) return Event::None;
        if (s.kind == Kind::HandsOff && (wrong_ & 1u << index_) == 0u) {
            passed_ |= 1u << index_;
            return finish(Event::Ok, now_ms);
        }
        return finish(Event::Missed, now_ms);
    }

    const Step &step() const noexcept { return steps_[shown_]; }
    bool finished() const noexcept { return index_ >= count_; }
    uint32_t passed() const noexcept { return passed_; }
    uint32_t wrong() const noexcept { return wrong_; } /* something else came first */

  private:
    enum class Verdict : uint8_t { Nothing, Right, Wrong };

    Verdict judge(const Step &s, const Input &in) const noexcept {
        const bool key = in.keys != base_.keys, press = in.presses != base_.presses;
        const Way pointer = way(in.x - base_.x, in.y - base_.y, 100);
        const Way scroll = way(in.right - base_.right, base_.up - in.up, 4);
        const bool volume = in.volume_presses != base_.volume_presses, lift = in.lifts != base_.lifts;
        const bool second = in.seconds != base_.seconds;
        const Way drag = way(in.to_x - in.from_x, in.to_y - in.from_y, kFull / 5);
        bool right = false;
        switch (s.kind) {
        case Kind::HandsOff:
            return in != base_ ? Verdict::Wrong : Verdict::Nothing;
        case Kind::Any:
            return key || press ? Verdict::Right : Verdict::Nothing;
        case Kind::Letter:
            right = key && in.letter == s.want;
            break;
        case Kind::Button:
            right = press && in.button == s.want;
            break;
        case Kind::Arrow:
            right = press && in.arrow == kArrows[s.want];
            break;
        case Kind::Pointer:
            right = pointer == s.want;
            break;
        case Kind::Scroll:
            right = scroll == s.want;
            break;
        case Kind::Volume:
            right = volume && in.volume == s.want;
            break;
        case Kind::Tap:
            right = lift && drag == kNoWay && place_of(in.from_x, in.from_y) == s.want;
            break;
        case Kind::Hold:
            right = second;
            break;
        case Kind::Drag:
            right = lift && drag == s.want;
            break;
        }
        if (right) return Verdict::Right;
        const bool any = key || press || pointer != kNoWay || scroll != kNoWay || volume || lift || second;
        return any ? Verdict::Wrong : Verdict::Nothing;
    }

    Event finish(Event e, uint32_t now_ms) noexcept {
        shown_ = index_++;
        asking_ = false;
        since_ = now_ms;
        quiet_since_ = now_ms;
        return e;
    }

    const Step *steps_;
    uint32_t count_;
    Input base_ = {}, last_ = {};
    uint32_t index_ = 0u, shown_ = 0u, since_ = 0u, quiet_since_ = 0u, passed_ = 0u, wrong_ = 0u, told_ = 0u;
    bool started_ = false, asking_ = false;
};

/* 5 x 7 letters, a byte per row, the leftmost column in bit 4. */
inline constexpr uint8_t kLetters[26][7] = {
    {0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}, /* A */
    {0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E}, /* B */
    {0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E}, /* C */
    {0x1E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x1E}, /* D */
    {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F}, /* E */
    {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10}, /* F */
    {0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F}, /* G */
    {0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}, /* H */
    {0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E}, /* I */
    {0x07, 0x02, 0x02, 0x02, 0x02, 0x12, 0x0C}, /* J */
    {0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11}, /* K */
    {0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F}, /* L */
    {0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11}, /* M */
    {0x11, 0x11, 0x19, 0x15, 0x13, 0x11, 0x11}, /* N */
    {0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}, /* O */
    {0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10}, /* P */
    {0x0E, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0D}, /* Q */
    {0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11}, /* R */
    {0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E}, /* S */
    {0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04}, /* T */
    {0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}, /* U */
    {0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04}, /* V */
    {0x11, 0x11, 0x11, 0x15, 0x15, 0x1B, 0x11}, /* W */
    {0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11}, /* X */
    {0x11, 0x11, 0x0A, 0x04, 0x04, 0x04, 0x04}, /* Y */
    {0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F}, /* Z */
};
inline constexpr uint32_t kBannerRows = 7u, kBannerColumns = 93u; /* what fits on the panel */

/* One row of a text in large letters, without spaces at its end. False: it is too long. */
inline constexpr bool banner_row(const char *text, uint32_t row, char (&out)[kBannerColumns + 1u]) noexcept {
    uint32_t at = 0u, end = 0u;
    for (; *text != '\0'; ++text) {
        const bool letter = *text >= 'A' && *text <= 'Z';
        const uint32_t width = letter ? 6u : 3u;
        if (at + width > kBannerColumns) return false;
        const uint32_t bits = letter ? kLetters[*text - 'A'][row] : 0u;
        for (uint32_t i = 0u; i < width; ++i) {
            const bool ink = i < 5u && (bits >> (4u - i) & 1u) != 0u;
            out[at++] = ink ? '#' : ' ';
            if (ink) end = at;
        }
    }
    out[end] = '\0';
    return true;
}

} // namespace malum::mt6893_guide
