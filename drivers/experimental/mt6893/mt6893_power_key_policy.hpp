// SPDX-License-Identifier: MIT
#pragma once
/* The Retroid Pocket 4 Pro's power key: decisions only, no hardware, so that tests/mt6893_power_key_test.cpp can check them. */

#include <stdint.h>

namespace malum::mt6893_power_key {

/* MT6359's TOPSTATUS, as Linux's drivers/input/keyboard/mtk-pmic-keys.c (GPL-2.0) reads it: bit 1 is the key's level, 0 while it is
 * pressed. */
inline constexpr uint16_t kStatus = 0x002Au, kReleased = 1u << 1;

/* A tap lasts at least 60 ms or so: no poll may be longer than that. */
inline constexpr uint32_t kStepMs = 40u, kConfirmMs = 5u;
/* macOS answers a key in the dark within a fraction of a second. If the screen is still off then, the key is sent again. */
inline constexpr uint32_t kRepeatMs = 1500u, kRepeats = 2u;

enum Mode : uint32_t {
    kOff = 0u,
    kWakeOnly =
        1u, /* only in the dark, as a tap of the Shift key: it wakes the screen and cannot mean anything else */
    kMac = 2u, /* always, as a Mac's power key: macOS decides */
};

/* The key as two reads in a row say. A key that is held when macOS starts counts only after it was released. */
class Key {
  public:
    /* True: the level is another one than before. Read once more after kConfirmMs and call confirm(). */
    bool suspects(uint16_t status) const noexcept { return ((status & kReleased) == 0u) != level_; }
    void confirm(uint16_t status) noexcept {
        level_ = (status & kReleased) == 0u;
        if (!level_) armed_ = true;
    }
    /* A power chip that does not answer holds no key. */
    void lost() noexcept { level_ = false; }
    bool pressed() const noexcept { return level_ && armed_; }

  private:
    bool level_ = true, armed_ = false;
};

/* What macOS gets. One step after the other: true is "down". */
class Sender {
  public:
    explicit constexpr Sender(uint32_t mode) noexcept : mode_(mode) {}

    /* `dark`: macOS has switched the display off. Returns whether the key is down for macOS. */
    bool step(uint32_t now_ms, bool pressed, bool dark) noexcept {
        const bool fresh = pressed && !pressed_;
        pressed_ = pressed;
        if (mode_ != kWakeOnly) return down_ = pressed;
        if (down_) { /* a tap: down for one step, however long the key is held */
            down_ = false;
            return false;
        }
        if (!dark) waits_ = false;
        if (fresh && dark) {
            waits_ = true;
            left_ = kRepeats;
            sent_ms_ = now_ms;
            return down_ = true;
        }
        if (waits_ && left_ != 0u && now_ms - sent_ms_ >= kRepeatMs) {
            --left_;
            ++repeats_;
            sent_ms_ = now_ms;
            return down_ = true;
        }
        return false;
    }
    uint32_t repeats() const noexcept { return repeats_; }

  private:
    uint32_t mode_, sent_ms_ = 0u, left_ = 0u, repeats_ = 0u;
    bool pressed_ = false, down_ = false, waits_ = false;
};

} // namespace malum::mt6893_power_key
