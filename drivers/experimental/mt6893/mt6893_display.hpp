// SPDX-License-Identifier: MIT
#pragma once
/* The MT6893's display: mt6893_display.cpp owns the overlays, mt6893_iomfb.cpp gives them to WindowServer. */
#include "mt6893_display_proto.hpp"
#include "vma2_kpi.hpp"

namespace malum::mt6893_display {

inline constexpr const char *kNode = "/arm-io/disp0"; /* pack.py */

/* A finished landscape desktop. The driver uses the surface until release(), which it calls on its own thread. The CPU sees its
 * pixels only after map(): the GPU turns most pictures by itself, and then no CPU touches them. */
struct Picture {
    display::scanout::Image image{};  /* pixels: null before map() */
    bool (*map)(Picture &) = nullptr; /* null: image.pixels is there already */
    uint32_t format = 0u;             /* IOSurface pixel format */
    Rect source{};                    /* the part to show, over the whole screen */
    bool has_dirty = false;
    Rect dirty{}; /* what changed since the last picture; counts only without scaling */
    void (*release)(void *surface, void *mapping) = nullptr;
    void *surface = nullptr, *mapping = nullptr;
    bool own_view =
        false; /* cached, while others write the memory past the cache: drop its lines before reading */
    uint64_t handed_over = 0u; /* show()'s: mt6893_gpu::hand_over() */
};

/* A swap that is on the glass since `time` (absolute time). Called on the driver's thread. True: its client was told. */
struct Shown {
    uint32_t id;
    uint64_t requested, time;
    const void *client; /* only to compare, it may be gone */
};
using ShownFn = bool (*)(const Shown &);

struct Statistics {
    uint64_t frames, flips, underflows, pictures, pixels_turned, cursor_moves, cursor_shapes, late_flips;
    uint64_t same, compare_us, turn_us;
    uint64_t by_gpu, hand_us,
        gpu_us; /* turned by the GPU; the CPU's work for that; how long it then slept until they were done */
    bool interrupt;
};

/* False if the image has no display node, or the display does not run as expected. */
bool start(ShownFn shown) noexcept;
/* Takes the picture, also when it fails. Waits until the picture before it has been copied, so that WindowServer may
 * draw into that one's surface as soon as this returns. May sleep. */
IOReturn show(const Picture &picture, const Shown &swap) noexcept;
bool can_show(const Picture &picture) noexcept;
/* Move, reshape or hide the pointer. No picture is drawn for it. */
IOReturn move_cursor(const display::scanout::Image &image, const SwapLayer &layer,
                     const Shown &swap) noexcept;
void hide_cursor(const Shown &swap) noexcept;
/* A swap that changes nothing on this display is shown with the next frame. */
void nothing_new(const Shown &swap) noexcept;
void set_power(bool on) noexcept;
/* While the display is off and nobody waits for a frame, no interrupt at the end of each one. Whatever needs one again, set_power() too,
 * switches it on by itself. Does not wait. */
void rest(bool allowed) noexcept;
bool is_on() noexcept; /* what macOS asked for last; true without this driver */
Statistics statistics() noexcept;
/* For mt6893_unfreeze.cpp. `waiting`: a picture was handed over and is not in a panel buffer yet. */
struct Life {
    uint64_t frames, pictures;
    bool on, waiting, pointer;
};
Life life() noexcept;
bool running() noexcept; /* start() has succeeded */
/* The text console again, until the next picture. */
void show_console() noexcept;
/* malum_display_test=SECONDS: mt6893_display_check.cpp */
void start_check() noexcept;
IOService *provider() noexcept;

} // namespace malum::mt6893_display
