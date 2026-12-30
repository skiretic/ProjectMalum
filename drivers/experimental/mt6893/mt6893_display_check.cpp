// SPDX-License-Identifier: MIT
/* A test of the display without WindowServer: boot-arg malum_display_test=SECONDS. Shows a landscape picture (arrow up,
 * red top left, green top right, blue low left, white low right), then
 *   1. redraws all of it as fast as it can, 2. moves a yellow box, 3. moves only the pointer,
 * each for a third of the time, prints what it cost, and gives the screen back to the text console.
 *
 * And one with the desktop: malum_display_drag=SECONDS. So long after the start a mouse of our own presses on the empty
 * desktop and drags a selection around for 20 s, three times, a minute apart, and each time the cost is printed.
 * malum_display_drag_x and _y: where it presses, for example on the title bar of a window. */

#include "mt6893_display.hpp"
#include "mt6893_hid.hpp"
#include "mt6893_touch_proto.hpp"

namespace malum::mt6893_display {
namespace {

constexpr int32_t kW = static_cast<int32_t>(kWidth), kH = static_cast<int32_t>(kHeight);
constexpr uint32_t kBgra = 0x42475241u;
constexpr int32_t kArrow = 48; /* the pointer's sides */
uint32_t g_seconds = 0u, g_drag_after = 0u;

void not_owned(void *, void *) noexcept {}

uint32_t background(int32_t x, int32_t y, uint32_t shade) noexcept {
    const auto near = [&](int32_t cx, int32_t cy) { return x / 100 == cx && y / 100 == cy; };
    if (near(0, 0)) return 0xFFFF0000u;
    if (near((kW - 1) / 100, 0)) return 0xFF00FF00u;
    if (near(0, (kH - 1) / 100)) return 0xFF0000FFu;
    if (near((kW - 1) / 100, (kH - 1) / 100)) return 0xFFFFFFFFu;
    const int32_t dx = x > kW / 2 ? x - kW / 2 : kW / 2 - x, dy = y - 200;
    if ((dy >= 0 && dy < 150 && dx <= dy) || (dy >= 150 && dy < 350 && dx < 50))
        return 0xFFFFFFFFu; /* arrow up */
    if (x % 100 == 0 || y % 100 == 0) return 0xFF606060u;
    return 0xFF000000u | ((static_cast<uint32_t>(y) / 8u + shade) & 0x3Fu);
}

void draw(uint32_t *pixels, Rect r, uint32_t shade, Rect box) noexcept {
    for (int32_t y = r.y; y < r.y + r.height; ++y)
        for (int32_t x = r.x; x < r.x + r.width; ++x)
            pixels[y * kW + x] = x >= box.x && x < box.x + box.width && y >= box.y && y < box.y + box.height
                                     ? 0xFFFFFF00u
                                     : background(x, y, shade);
}

bool present(uint32_t *pixels) noexcept {
    Picture p;
    p.image = {reinterpret_cast<const uint8_t *>(pixels), kWidth, kHeight, kWidth * 4u,
               kWidth * kHeight * 4u};
    p.format = kBgra;
    p.source = {0, 0, kW, kH};
    p.release = not_owned;
    const uint64_t before = statistics().pictures;
    if (show(p, Shown{}) != kIOReturnSuccess) return false;
    for (uint32_t waited = 0u; statistics().pictures == before; ++waited) { /* the driver still reads it */
        if (waited > 1000u) return false;
        kpi_IOSleep(1u);
    }
    return true;
}

void report(const char *what, const Statistics &a, const Statistics &b, uint64_t us) noexcept {
    const uint64_t pictures = b.pictures - a.pictures, ms = us / 1000u ? us / 1000u : 1u;
    klog("[MT6893-DISP] test, %s: %llu ms, %llu frame ends (%llu a second), %llu pictures, each %llu us to "
         "compare and "
         "%llu us to turn %llu pixels, %llu pointer moves, %llu underflows, %llu late\n",
         what, ms, b.frames - a.frames, (b.frames - a.frames) * 1000u / ms, pictures,
         pictures ? (b.compare_us - a.compare_us) / pictures : 0u,
         pictures ? (b.turn_us - a.turn_us) / pictures : 0u,
         pictures ? (b.pixels_turned - a.pixels_turned) / pictures : 0u, b.cursor_moves - a.cursor_moves,
         b.underflows - a.underflows, b.late_flips - a.late_flips);
}

/* Call step(n) until the time is up. */
template <class Step> void phase(const char *what, Step step) noexcept {
    const Statistics before = statistics();
    const uint64_t start = now_usec(), length = g_seconds * 1000000ull / 3u;
    for (int32_t n = 0; now_usec() - start < length; ++n)
        if (!step(n)) {
            klog("[MT6893-DISP] test, %s: step %d FAILED\n", what, n);
            break;
        }
    report(what, before, statistics(), now_usec() - start);
}

/* There and back again. */
int32_t swing(int32_t n, int32_t span) noexcept {
    const int32_t at = n % (2 * span);
    return at < span ? at : 2 * span - 1 - at;
}

void check(void *) noexcept {
    auto *pixels = static_cast<uint32_t *>(kpi_IOMallocData(kWidth * kHeight * 4u));
    auto *arrow = static_cast<uint32_t *>(kpi_IOMallocData(static_cast<size_t>(kArrow * kArrow) * 4u));
    if (!pixels || !arrow) return;
    for (int32_t y = 0; y < kArrow; ++y)
        for (int32_t x = 0; x < kArrow; ++x)
            arrow[y * kArrow + x] = x > y                                 ? 0u
                                    : x == 0 || x == y || y == kArrow - 1 ? 0xFFFFFFFFu
                                                                          : 0x80800080u;
    const display::scanout::Image image{reinterpret_cast<const uint8_t *>(arrow), kArrow, kArrow, kArrow * 4u,
                                        kArrow * kArrow * 4u};
    const Rect all{0, 0, kW, kH};
    phase("whole pictures", [&](int32_t n) {
        draw(pixels, all, static_cast<uint32_t>(n), {});
        return present(pixels);
    });
    Rect box{0, 600, 120, 60};
    phase("a moving box", [&](int32_t n) {
        const Rect before = box;
        box.x = swing(8 * n, kW - box.width);
        draw(pixels, clip(both(before, box), kW, kH), 0u, box);
        return present(pixels);
    });
    phase("the pointer alone", [&](int32_t n) {
        SwapLayer layer;
        layer.source = {0, 0, kArrow, kArrow};
        layer.destination = {swing(4 * n, kW), swing(3 * n, kH), kArrow, kArrow};
        kpi_IOSleep(16u);
        return move_cursor(image, layer, Shown{}) == kIOReturnSuccess;
    });
    show_console();
    kpi_IOSleep(100u);
    kpi_IOFreeData(pixels, kWidth * kHeight * 4u);
    kpi_IOFreeData(arrow, static_cast<size_t>(kArrow * kArrow) * 4u);
    klog("[MT6893-DISP] test done\n");
}

mt6893_hid::Device g_mouse = mt6893_hid::device("Malum Test Mouse", mt6893_touch::kTabletDescriptor,
                                                sizeof(mt6893_touch::TouchReport), 0x01u, 0x02u);

void point(int32_t x, int32_t y, bool pressed) noexcept {
    const uint32_t h = static_cast<uint32_t>(x * mt6893_touch::kLogicalMax / (kW - 1)),
                   v = static_cast<uint32_t>(y * mt6893_touch::kLogicalMax / (kH - 1));
    const mt6893_touch::TouchReport r{pressed ? mt6893_touch::kPressed : uint8_t{0}, static_cast<uint8_t>(h),
                                      static_cast<uint8_t>(h >> 8), static_cast<uint8_t>(v),
                                      static_cast<uint8_t>(v >> 8)};
    (void)mt6893_hid::deliver(g_mouse, &r);
    kpi_IOSleep(16u);
}

void drag(void *) noexcept {
    kpi_IOSleep(g_drag_after * 1000u);
    IOService *provider = mt6893_hid::find_node("/arm-io");
    if (!provider || !mt6893_hid::publish(g_mouse, provider)) {
        klog("[MT6893-DISP] drag test: no mouse\n");
        return;
    }
    kpi_IOSleep(5000u); /* until Apple's event driver has it */
    const int32_t x = mt6893_hid::number_arg("malum_display_drag_x", 200),
                  y = mt6893_hid::number_arg("malum_display_drag_y", 150);
    for (uint32_t round = 0u; round < 3u; ++round) {
        for (uint32_t i = 0u; i < 30u; ++i)
            point(x, y, false);
        const Statistics before = statistics();
        const uint64_t start = now_usec();
        for (int32_t n = 0; now_usec() - start < 20000000u; n += n != 0 || now_usec() - start > 500000u)
            point(x + swing(8 * n, kW - 150 - x), y + swing(5 * n, kH - 150 - y), true);
        report("dragging on the desktop", before, statistics(), now_usec() - start);
        point(x, y, false);
        kpi_IOSleep(60000u);
    }
}

} // namespace

void start_check() noexcept {
    if (kpi_PE_parse_boot_argn("malum_display_drag", &g_drag_after, sizeof(g_drag_after)) && g_drag_after &&
        g_drag_after <= 3600u)
        (void)kpi_IOCreateThread(drag, nullptr);
    if (!kpi_PE_parse_boot_argn("malum_display_test", &g_seconds, sizeof(g_seconds)) || !g_seconds ||
        g_seconds > 600u)
        return;
    (void)kpi_IOCreateThread(check, nullptr);
}

} // namespace malum::mt6893_display
