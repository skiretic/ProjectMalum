// SPDX-License-Identifier: MIT
#pragma once
/* ORIENTATION: how the picture stands on the panel, the one place for it, for the gamepad and the touchscreen.
 *
 * The boot-arg malum_rotate is the angle by which someone who holds the device in landscape, A/B/X/Y on the right, would
 * have to turn it clockwise to see the picture upright.
 *   0 (the default): the picture is upright in landscape. It does not matter who turned it, a display driver or macOS
 *      itself: macOS applies mouse movements, arrow keys and absolute positions to the picture as the user sees it.
 *   90: nobody turned it. The panel's own picture is portrait, with its bottom at A/B/X/Y.
 * In every case the pointer moves towards the side of the device that the stick is pushed to, and a touch lands under
 * the finger. */

#include <stdint.h>

namespace malum::mt6893_orientation {

struct Vector {
    int32_t x, y; /* right and down are positive */
};
enum Direction : uint8_t { kUp, kRight, kDown, kLeft }; /* clockwise, so that turning is an addition */

inline constexpr bool quarter_turns(int degrees, uint32_t &quarters) noexcept {
    if (degrees < 0 || degrees >= 360 || degrees % 90 != 0) return false;
    quarters = static_cast<uint32_t>(degrees / 90);
    return true;
}

/* A movement, from the directions of the device in landscape to the picture's. */
inline constexpr Vector turn(Vector v, uint32_t quarters) noexcept {
    for (uint32_t i = 0u; i < quarters; ++i)
        v = {-v.y, v.x};
    return v;
}
inline constexpr uint32_t turn(uint32_t direction, uint32_t quarters) noexcept {
    return (direction + quarters) % 4u;
}

inline constexpr int32_t kPanelWidth = 750, kPanelHeight = 1334; /* pixels, as the panel scans */

inline constexpr Vector picture_size(uint32_t quarters) noexcept {
    return quarters % 2u == 0u ? Vector{kPanelHeight, kPanelWidth} : Vector{kPanelWidth, kPanelHeight};
}
/* A place, from the panel's pixels to the picture's. Landscape's (x, y) is the panel's (749 - y, x). */
inline constexpr Vector place(Vector panel, uint32_t quarters) noexcept {
    Vector v = {panel.y, kPanelWidth - 1 - panel.x};
    for (uint32_t i = 0u; i < quarters; ++i)
        v = {picture_size(i).y - 1 - v.y, v.x};
    return v;
}

} // namespace malum::mt6893_orientation
