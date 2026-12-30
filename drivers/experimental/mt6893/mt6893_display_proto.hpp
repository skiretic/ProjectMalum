// SPDX-License-Identifier: MIT
#pragma once
/* The MT6893's scanout as mt6893_display.cpp drives it: a landscape desktop on a panel that is mounted turned, two
 * buffers to flip between, and a cursor on an overlay layer of its own. No kernel calls: tests/mt6893_display_test.cpp
 * runs it against a model of the registers.
 *
 * The bootloader or Linux has set up clocks, panel and data path. This only moves what the overlays read:
 * layer 0 of OVL0_2L (the desktop) and layer 3 of OVL0, which lies above it (the cursor). Registers are written right
 * after RDMA0 has finished a frame, so a frame never mixes two states.
 *
 * Register facts from Linux (GPL-2.0): drivers/gpu/drm/mediatek/mtk_disp_ovl.c and mtk_disp_rdma.c, and the MT6893 device tree.
 * No code taken. */

#include <stdint.h>

#include "display_scanout.hpp"

namespace malum::mt6893_display {

using display::scanout::Rect;

inline constexpr uint32_t kWidth = 1334u, kHeight = 750u; /* what macOS sees */
inline constexpr uint32_t kPanelWidth = kHeight, kPanelHeight = kWidth;
inline constexpr uint32_t kPanelPitch = 3008u;      /* bytes; pack.py, screen.h */
inline constexpr uint32_t kRefreshMilliHz = 60088u; /* 74.927 MHz / (901 x 1384) */

/* The bootloader's three framebuffers. macOS's text console is in the middle one and stays there. */
inline constexpr uint32_t kBuffers = 2u;
inline constexpr uint32_t kBufferStep = 0x3F0000u;
inline constexpr uint32_t kConsoleAt = kBufferStep;
inline constexpr uint32_t kBufferAt[kBuffers + 1u] = {0u, 2u * kBufferStep, kConsoleAt};
inline constexpr int32_t kConsoleBuffer = kBuffers; /* flip() to it brings the text back */
inline constexpr uint32_t kFrameBytes = kPanelPitch * kPanelHeight;
/* Cursor pictures lie behind the pixels of each framebuffer. */
inline constexpr uint32_t kCursorSide = 160u, kCursorPitch = kCursorSide * 4u, kCursorBanks = 3u;
inline constexpr uint32_t kCursorAt = 0x3D4000u;
static_assert(kFrameBytes <= kCursorAt && kCursorAt + kCursorPitch * kCursorSide <= kBufferStep);
static_assert(kCursorPitch % 64u == 0u);

/* Landscape (x, y) is panel (749 - y, x). */
constexpr Rect to_panel(Rect r) noexcept {
    return {static_cast<int32_t>(kPanelWidth) - r.y - r.height, r.x, r.height, r.width};
}

constexpr int32_t smaller(int32_t a, int32_t b) noexcept {
    return a < b ? a : b;
}
constexpr int32_t larger(int32_t a, int32_t b) noexcept {
    return a > b ? a : b;
}

/* Empty (all 0) if nothing is left. Any input is safe. */
constexpr Rect clip(Rect r, int32_t width, int32_t height) noexcept {
    if (r.width <= 0 || r.height <= 0) return {};
    const int64_t right = static_cast<int64_t>(r.x) + r.width, bottom = static_cast<int64_t>(r.y) + r.height;
    const int32_t x0 = larger(r.x, 0), y0 = larger(r.y, 0);
    const int32_t x1 = right > width ? width : static_cast<int32_t>(right);
    const int32_t y1 = bottom > height ? height : static_cast<int32_t>(bottom);
    if (x0 >= x1 || y0 >= y1) return {};
    return {x0, y0, x1 - x0, y1 - y0};
}

constexpr Rect both(Rect a, Rect b) noexcept {
    const int32_t x0 = smaller(a.x, b.x), y0 = smaller(a.y, b.y);
    return {x0, y0, larger(a.x + a.width, b.x + b.width) - x0, larger(a.y + a.height, b.y + b.height) - y0};
}
constexpr int64_t area(Rect r) noexcept {
    return static_cast<int64_t>(r.width) * r.height;
}

/* What a buffer has missed, as a few rectangles of the landscape picture. They may overlap. */
struct Damage {
    static constexpr uint32_t kRects = 4u;
    Rect rects[kRects]{};
    uint32_t count = 0u;

    void add(Rect r) noexcept {
        r = clip(r, static_cast<int32_t>(kWidth), static_cast<int32_t>(kHeight));
        if (!r.width) return;
        for (;;) {
            /* Join with one that costs no more pixels together than apart; when the list is full, with the cheapest. */
            uint32_t best = kRects;
            int64_t least = 0;
            for (uint32_t i = 0u; i < count; ++i) {
                const int64_t extra = area(both(rects[i], r)) - area(rects[i]) - area(r);
                if (best == kRects || extra < least) {
                    best = i;
                    least = extra;
                }
            }
            if (best == kRects || (least > 0 && count < kRects)) break;
            r = both(rects[best], r);
            rects[best] = rects[--count];
        }
        rects[count++] = r;
    }
    void join(const Damage &d) noexcept {
        for (uint32_t i = 0u; i < d.count; ++i)
            add(d.rects[i]);
    }
    void all() noexcept {
        count = 0u;
        add(Rect{0, 0, static_cast<int32_t>(kWidth), static_cast<int32_t>(kHeight)});
    }
    int64_t pixels() const noexcept {
        int64_t n = 0;
        for (uint32_t i = 0u; i < count; ++i)
            n += area(rects[i]);
        return n;
    }
};

/* RGBA half float to the panel's B, G, R, A bytes. WindowServer's pictures are sRGB with an extended range: clamped. */
struct HalfTable {
    static constexpr uint32_t kOne = 0x3C00u;
    uint8_t to8[kOne + 1u];

    void fill() noexcept {
        for (uint32_t h = 0u; h <= kOne; ++h) {
            const uint32_t exponent = h >> 10, shift = 25u - exponent; /* value = mantissa / 2^shift */
            const uint32_t mantissa = (h & 0x3FFu) | 0x400u;
            to8[h] =
                exponent < 5u ? 0u : static_cast<uint8_t>((mantissa * 255u + (1u << (shift - 1u))) >> shift);
        }
    }
    uint32_t channel(uint64_t h) const noexcept { /* negative: 0. Above 1, infinity, not a number: 255. */
        const uint32_t v = static_cast<uint32_t>(h) & 0xFFFFu;
        return v <= kOne ? to8[v] : v & 0x8000u ? 0u : 255u;
    }
    uint32_t pixel(uint64_t p) const noexcept {
        return 0xFF000000u | channel(p) << 16 | channel(p >> 16) << 8 | channel(p >> 32);
    }
};

/* The last landscape picture, kept in cached memory. WindowServer hands over a whole picture although little of it is
 * new, and usually names no dirty rectangle. Comparing costs far less than turning: cached reads against writes to a
 * panel buffer that cannot be cached. The panel is then turned from here, so WindowServer's surface is free early.
 * Its half-float pictures are kept as they are too, so that only new pixels have to be converted. */
struct LastPicture {
    uint32_t *pixels; /* for the panel: kWidth x kHeight, 8-byte aligned */
    uint64_t *halves; /* the same as half floats, once there was such a picture */
    const HalfTable *table;
    bool halves_valid = false;

    static constexpr int32_t kBand = 16; /* rows that share one rectangle */

    /* Take over `within` of a picture whose row y is row(y), 8-byte aligned. Returns what has changed. */
    template <class Row> Damage update(Rect within, bool half, Row row) noexcept {
        within = clip(within, static_cast<int32_t>(kWidth), static_cast<int32_t>(kHeight));
        const bool fresh = half && !halves_valid;
        if (fresh) within = {0, 0, static_cast<int32_t>(kWidth), static_cast<int32_t>(kHeight)};
        halves_valid = half;
        Damage changed;
        Rect band{};
        const int32_t x = within.x, w = within.width;
        for (int32_t y = within.y; y < within.y + within.height; ++y) {
            if (band.width && y % kBand == 0) {
                changed.add(band);
                band = {};
            }
            const auto *from = reinterpret_cast<const uint64_t *>(row(y));
            uint32_t *out = pixels + static_cast<uint32_t>(y) * kWidth;
            Rect line{0, y, 0, 1};
            if (half) {
                uint64_t *kept = halves + static_cast<uint32_t>(y) * kWidth;
                int32_t a = x, b = x + w;
                if (!fresh) differing(from, kept, a, b);
                for (int32_t i = a; i < b; ++i) {
                    kept[i] = from[i];
                    out[i] = table->pixel(from[i]);
                }
                line.x = a;
                line.width = b - a;
            } else { /* two pixels at a time; kWidth is even */
                auto *kept = reinterpret_cast<uint64_t *>(out);
                int32_t a = x / 2, b = (x + w + 1) / 2;
                differing(from, kept, a, b);
                for (int32_t i = a; i < b; ++i)
                    kept[i] = from[i];
                line.x = 2 * a;
                line.width = 2 * (b - a);
            }
            if (line.width) band = band.width ? both(band, line) : line;
        }
        if (band.width) changed.add(band);
        return changed;
    }

  private:
    /* Narrow [a, b) to what differs at its ends; empty if nothing does. */
    static void differing(const uint64_t *from, const uint64_t *kept, int32_t &a, int32_t &b) noexcept {
        while (a < b && from[a] == kept[a])
            ++a;
        while (a < b && from[b - 1] == kept[b - 1])
            --b;
    }
};

/* ---- registers, as offsets from 0x14000000 ---- */

inline constexpr uint32_t kOvl0 = 0x0000u, kOvl0_2l = 0x1000u, kRdma0 = 0x3000u, kRegsSize = 0x4000u;
inline constexpr uint32_t kOvlEnable = 0x00Cu, kOvlRoiSize = 0x020u, kOvlLayers = 0x02Cu;
constexpr uint32_t ovl_con(uint32_t n) noexcept {
    return 0x030u + 0x20u * n;
}
constexpr uint32_t ovl_size(uint32_t n) noexcept {
    return 0x038u + 0x20u * n;
}
constexpr uint32_t ovl_offset(uint32_t n) noexcept {
    return 0x03Cu + 0x20u * n;
}
constexpr uint32_t ovl_pitch_high(uint32_t n) noexcept {
    return 0x040u + 0x20u * n;
}
constexpr uint32_t ovl_pitch(uint32_t n) noexcept {
    return 0x044u + 0x20u * n;
}
constexpr uint32_t ovl_fetch(uint32_t n) noexcept {
    return 0x0C0u + 0x20u * n;
}
constexpr uint32_t ovl_fetch_priority(uint32_t n) noexcept {
    return 0x0C8u + 0x20u * n;
}
constexpr uint32_t ovl_address(uint32_t n) noexcept {
    return 0xF40u + 0x20u * n;
}
inline constexpr uint32_t kConFormat = 0xF000u, kConArgb8888 = 0x2000u; /* B, G, R, A in memory */
inline constexpr uint32_t kConBlend = 1u << 8, kConOpaque = 0xFFu;
inline constexpr uint32_t kPitchIgnoreAlpha = 1u << 28;
inline constexpr uint32_t kFetchPriority = 0x100u << 16 | 0x100u; /* a quarter of the 10-bit range */
inline constexpr uint32_t kRdmaIntEnable = 0x000u, kRdmaIntStatus = 0x004u; /* status: write 0 to clear */
inline constexpr uint32_t kFrameEnd = 1u << 2, kUnderflow = 1u << 4;

inline constexpr uint32_t kDesktopLayer = 0u, kCursorLayer = 3u;

struct Cursor {
    bool visible = false;
    uint32_t bank = 0u;
    Rect rect{}; /* landscape; width and height are those of the picture in the bank */

    bool operator==(const Cursor &o) const noexcept {
        return visible == o.visible && bank == o.bank && rect.x == o.rect.x && rect.y == o.rect.y &&
               rect.width == o.rect.width && rect.height == o.rect.height;
    }
};

/* When did each swap reach the glass? WindowServer is told, and passes it on to the program as its drawable's presentedTime.
 * A picture is on the glass once it is copied and a frame has ended since: the next frame shows it. A swap that only moves the
 * pointer, or changes nothing, waits for the end of the frame alone. Swaps are told in their order. No lock here. */
template <typename Shown> struct SwapTimes {
    static constexpr uint32_t kMost = 32u;
    struct Entry {
        Shown swap;
        bool waits_for_copy;
        uint64_t time; /* end of the frame before the one that shows it, 0: not yet */
    };
    Entry *list; /* kMost of them */
    uint32_t count;

    void add(const Shown &swap, bool waits_for_copy) noexcept {
        if (count == kMost) remove_first(); /* nobody is told for a while (display off) */
        list[count++] = Entry{swap, waits_for_copy, 0u};
    }
    /* Whatever came so far is in the buffer that the next frame shows. */
    void copied() noexcept {
        for (uint32_t i = 0u; i < count; ++i)
            list[i].waits_for_copy = false;
    }
    /* True: there is something to tell. */
    bool frame_ended(uint64_t now) noexcept {
        bool news = false;
        for (uint32_t i = 0u; i < count; ++i)
            if (!list[i].waits_for_copy && !list[i].time) {
                list[i].time = now;
                news = true;
            }
        return news;
    }
    bool ready() const noexcept { return count && list[0].time; }
    /* The oldest that is on the glass, with its time. */
    bool take(Shown &out) noexcept {
        if (!ready()) return false;
        out = list[0].swap;
        out.time = list[0].time;
        remove_first();
        return true;
    }

  private:
    void remove_first() noexcept {
        --count;
        for (uint32_t i = 0u; i < count; ++i)
            list[i] = list[i + 1u];
    }
};

inline constexpr uint32_t kGaps = 4u;

/* Not locked: the caller holds one lock, which the interrupt handler takes too. */
template <typename Regs> struct Scanout {
    const Regs *hw = nullptr;
    uint32_t base = 0u;            /* physical address of the three framebuffers */
    int32_t front = -1, next = -1; /* buffers; front -1: the console is still on screen */
    Cursor cursor_now, cursor_next;
    bool on = true, on_next = true;
    uint64_t frames = 0u, flips = 0u, underflows = 0u;
    uint64_t flipped_at = 0u; /* 'frames' at the last flip */
    uint64_t gaps[kGaps]{};   /* flips 1, 2, 3 and at least 4 refreshes after the one before */

    /* Is the display running the way this driver knows? */
    bool usable() const noexcept {
        const uint32_t con = hw->rd32(kOvl0_2l + ovl_con(kDesktopLayer));
        return (hw->rd32(kOvl0_2l + kOvlEnable) & 1u) && (hw->rd32(kOvl0 + kOvlEnable) & 1u) &&
               (hw->rd32(kOvl0_2l + kOvlLayers) & 1u << kDesktopLayer) &&
               hw->rd32(kOvl0_2l + ovl_size(kDesktopLayer)) == (kPanelHeight << 16 | kPanelWidth) &&
               (con & kConFormat) == kConArgb8888;
    }

    uint32_t buffer_address(uint32_t b) const noexcept { return base + kBufferAt[b]; }
    uint32_t bank_address(uint32_t b) const noexcept { return base + b * kBufferStep + kCursorAt; }

    /* A buffer that is neither on screen nor about to be, or -1: wait for the next frame. */
    int32_t free_buffer() const noexcept {
        if (next >= 0) return -1;
        return front == 0 ? 1 : 0;
    }
    void flip(int32_t buffer) noexcept { next = buffer; } /* one that free_buffer() gave, or kConsoleBuffer */

    /* A bank that nothing reads. Of three, one is on screen and one may be waiting. */
    uint32_t free_bank() const noexcept {
        uint32_t b = 0u;
        while (b == cursor_now.bank || b == cursor_next.bank)
            ++b;
        return b;
    }

    void write_cursor(const Cursor &c) const noexcept {
        const uint32_t layers = hw->rd32(kOvl0 + kOvlLayers), bit = 1u << kCursorLayer;
        const Rect panel = to_panel(c.rect);
        const Rect seen =
            c.visible ? clip(panel, static_cast<int32_t>(kPanelWidth), static_cast<int32_t>(kPanelHeight))
                      : Rect{};
        if (!seen.width) {
            hw->wr32(kOvl0 + kOvlLayers, layers & ~bit);
            hw->wr32(kOvl0 + ovl_fetch(kCursorLayer), 0u);
            return;
        }
        const uint32_t skip = static_cast<uint32_t>(seen.y - panel.y) * kCursorPitch +
                              static_cast<uint32_t>(seen.x - panel.x) * 4u;
        hw->wr32(kOvl0 + ovl_con(kCursorLayer), kConArgb8888 | kConBlend | kConOpaque);
        hw->wr32(kOvl0 + ovl_pitch_high(kCursorLayer), 0u);
        hw->wr32(kOvl0 + ovl_pitch(kCursorLayer), kCursorPitch);
        hw->wr32(kOvl0 + ovl_size(kCursorLayer),
                 static_cast<uint32_t>(seen.height) << 16 | static_cast<uint32_t>(seen.width));
        hw->wr32(kOvl0 + ovl_offset(kCursorLayer),
                 static_cast<uint32_t>(seen.y) << 16 | static_cast<uint32_t>(seen.x));
        hw->wr32(kOvl0 + ovl_address(kCursorLayer), bank_address(c.bank) + skip);
        hw->wr32(kOvl0 + ovl_fetch_priority(kCursorLayer), kFetchPriority);
        hw->wr32(kOvl0 + ovl_fetch(kCursorLayer), 1u);
        hw->wr32(kOvl0 + kOvlLayers, layers | bit);
    }

    /* Write what has changed. Right after the end of a frame only, or with the display off. True if it flipped. */
    bool commit() noexcept {
        const bool switched = on != on_next, flipped = next >= 0;
        if (flipped) {
            hw->wr32(kOvl0_2l + ovl_pitch(kDesktopLayer), kPanelPitch | kPitchIgnoreAlpha);
            hw->wr32(kOvl0_2l + ovl_address(kDesktopLayer), buffer_address(static_cast<uint32_t>(next)));
            front = next;
            next = -1;
            /* The first one has none before it. 0: written without the end of a frame (a lost interrupt), no measure. */
            const uint64_t gap = frames - flipped_at;
            if (flips && gap) ++gaps[(gap < kGaps ? gap : kGaps) - 1u];
            flipped_at = frames;
            ++flips;
        }
        if (switched) {
            on = on_next;
            const uint32_t layers = hw->rd32(kOvl0_2l + kOvlLayers), bit = 1u << kDesktopLayer;
            hw->wr32(kOvl0_2l + kOvlLayers, on ? layers | bit : layers & ~bit);
        }
        if (switched || !(cursor_next == cursor_now)) {
            Cursor c = cursor_next;
            c.visible = c.visible && on;
            write_cursor(c);
            cursor_now = cursor_next;
        }
        return flipped;
    }

    /* The interrupt: acknowledges what it saw, and says if a frame has ended. */
    bool frame_ended() noexcept {
        const uint32_t status = hw->rd32(kRdma0 + kRdmaIntStatus);
        if (!status) return false;
        hw->wr32(kRdma0 + kRdmaIntStatus, ~status);
        if (status & kUnderflow) ++underflows;
        if (!(status & kFrameEnd)) return false;
        ++frames;
        return true;
    }
    void interrupt_on() const noexcept {
        hw->wr32(kRdma0 + kRdmaIntStatus, 0u);
        hw->wr32(kRdma0 + kRdmaIntEnable, hw->rd32(kRdma0 + kRdmaIntEnable) | kFrameEnd);
    }
    void interrupt_off() const noexcept {
        hw->wr32(kRdma0 + kRdmaIntEnable, 0u);
        hw->wr32(kRdma0 + kRdmaIntStatus, 0u);
    }
};

/* When the interrupt at the end of each frame may be off: with the display off, until somebody needs a frame. */
class FrameRest {
  public:
    void allow(bool allowed) noexcept { allowed_ = allowed; }
    /* Somebody does. True: switch it on. */
    bool needed() noexcept {
        const bool on = resting_;
        resting_ = false;
        return on;
    }
    enum class Look { Nothing, Stopped, SwitchOff };
    /* Each time that the copier has waited. `quiet`: for its whole time, with nothing to do. `frames`: some ended meanwhile. `idle`: the
     * display is off, what macOS last wanted is in the registers, and nobody waits to be told. A frame that did not come is a fault only
     * if the interrupt was on for the whole wait. */
    Look look(bool quiet, bool frames, bool idle) noexcept {
        const bool rested = rested_;
        Look result = Look::Nothing;
        if (quiet && !rested && !frames) {
            result = Look::Stopped;
        } else if (quiet && allowed_ && idle && !resting_) {
            resting_ = true;
            result = Look::SwitchOff;
        }
        rested_ = resting_;
        return result;
    }

  private:
    bool allowed_ = false, resting_ = false, rested_ = false;
};

/* ---- WindowServer's swap ---- */

/* Where the fields of the swap record are: kpi::kSwap* from the kernel that the kext is built for. */
struct SwapLayout {
    uint32_t bytes, id, surfaces, sources, destinations, updates, disabled, dirty, dirty_valid,
        has_brightness, brightness; /* the last two: 0 if unknown */
};

struct SwapLayer {
    bool changed = false;  /* else the layer stays as it was */
    uint32_t surface = 0u; /* 0: off */
    Rect source{}, destination{};
};

struct Swap {
    uint32_t id = 0u;
    uint64_t requested = 0u; /* when the client wants it shown */
    SwapLayer desktop, cursor;
    bool other_layers = false; /* layers that this display does not have */
    bool has_dirty = false;
    Rect dirty{};
    uint64_t brightness = 0u; /* nits, the bits of a double; 0: as it was */

    static bool read(const void *record, uint32_t bytes, const SwapLayout &at, Swap &out) noexcept {
        if (!record || bytes != at.bytes) return false;
        const auto *p = static_cast<const uint8_t *>(record);
        const auto word = [p](uint32_t offset) {
            return *reinterpret_cast<const uint32_t *>(p + (offset & ~3u));
        };
        const auto rect = [&](uint32_t offset) {
            return Rect{static_cast<int32_t>(word(offset)), static_cast<int32_t>(word(offset + 4u)),
                        static_cast<int32_t>(word(offset + 8u)), static_cast<int32_t>(word(offset + 12u))};
        };
        const auto layer = [&](uint32_t n) {
            SwapLayer l;
            l.changed = (word(at.updates) >> n & 1u) != 0u;
            if (l.changed && !(word(at.disabled) >> n & 1u)) l.surface = word(at.surfaces + 4u * n);
            l.source = rect(at.sources + 16u * n);
            l.destination = rect(at.destinations + 16u * n);
            return l;
        };
        out = Swap{};
        out.id = word(at.id);
        out.requested = word(0u) | static_cast<uint64_t>(word(4u)) << 32;
        out.desktop = layer(0u);
        out.cursor = layer(1u);
        out.other_layers = layer(2u).surface != 0u || layer(3u).surface != 0u;
        out.has_dirty = (word(at.dirty_valid) & 1u) != 0u;
        out.dirty = rect(at.dirty);
        if (at.has_brightness != 0u && p[at.has_brightness] != 0u)
            for (uint32_t i = 0u; i < 8u; ++i) /* not aligned */
                out.brightness |= static_cast<uint64_t>(p[at.brightness + i]) << 8u * i;
        return true;
    }
};

/* The cursor's picture, straight alpha, nearest sample where macOS wants another size. Larger ones are cut off at
 * kCursorSide. */
struct CursorPicture {
    enum Result { refused, same, changed };
    uint32_t pixels[kCursorSide * kCursorSide];
    int32_t width, height;

    Result draw(const display::scanout::Image &from, Rect source, int32_t to_width,
                int32_t to_height) noexcept {
        const auto side = static_cast<int32_t>(kCursorSide);
        if (!from.pixels || !source.fits(from.width, from.height) || to_width <= 0 || to_height <= 0 ||
            static_cast<uint64_t>(from.pitch) * from.height > from.bytes || (from.pitch & 3u) != 0u ||
            static_cast<uint64_t>(from.width) * 4u > from.pitch ||
            (reinterpret_cast<uintptr_t>(from.pixels) & 3u))
            return refused;
        const int32_t w = smaller(to_width, side), h = smaller(to_height, side);
        Result result = w != width || h != height ? changed : same;
        for (int32_t y = 0; y < h; ++y) {
            const int64_t sy = source.y + (2 * static_cast<int64_t>(y) + 1) * source.height /
                                              (2 * static_cast<int64_t>(to_height));
            const auto *row =
                reinterpret_cast<const uint32_t *>(from.pixels + static_cast<uint64_t>(sy) * from.pitch);
            uint32_t *out = pixels + static_cast<uint32_t>(y) * kCursorSide;
            for (int32_t x = 0; x < w; ++x) {
                const int64_t sx = source.x + (2 * static_cast<int64_t>(x) + 1) * source.width /
                                                  (2 * static_cast<int64_t>(to_width));
                if (out[x] == row[sx]) continue;
                out[x] = row[sx];
                result = changed;
            }
        }
        width = w;
        height = h;
        return result;
    }
};

} // namespace malum::mt6893_display
