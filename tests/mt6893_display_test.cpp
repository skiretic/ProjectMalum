// SPDX-License-Identifier: MIT
// Host test of drivers/experimental/mt6893/mt6893_display_proto.hpp: geometry, damage, the swap record, and page flips and the cursor
// layer against a model of the MT6893's overlays that scans a frame out of memory, as the panel would show it.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <random>
#include <vector>

#include "../boards/experimental/retroid-pocket-4-pro/kext/rotate.h"
#include "mt6893_display_proto.hpp"

using namespace malum::mt6893_display;
using malum::display::scanout::Image;

#define CHECK(x)                                                                                                       \
    do {                                                                                                               \
        if (!(x)) {                                                                                                    \
            std::printf("%s:%d: %s\n", __FILE__, __LINE__, #x);                                                        \
            std::exit(1);                                                                                              \
        }                                                                                                              \
    } while (0)

namespace {

constexpr uint32_t kBase = 0x7E3B0000u;

struct Model {
    std::vector<uint8_t> memory = std::vector<uint8_t>(3u * kBufferStep);
    mutable std::map<uint32_t, uint32_t> r;
    bool scanning = false;
    mutable unsigned writes = 0u, late = 0u; // writes to the overlays while a frame is read

    Model() { // as Linux leaves it, with the loader's change of address
        r[kOvl0 + kOvlEnable] = r[kOvl0_2l + kOvlEnable] = 1u;
        r[kOvl0_2l + kOvlLayers] = 1u;
        r[kOvl0_2l + ovl_con(0u)] = 0x21FFu;
        r[kOvl0_2l + ovl_size(0u)] = kPanelHeight << 16 | kPanelWidth;
        r[kOvl0_2l + ovl_pitch(0u)] = kPanelPitch;
        r[kOvl0_2l + ovl_address(0u)] = kBase + kConsoleAt;
    }
    uint32_t rd32(uint32_t at) const { return r[at]; }
    void wr32(uint32_t at, uint32_t v) const {
        if (at == kRdma0 + kRdmaIntStatus) { // a bit written as 0 is cleared
            r[at] &= v;
            return;
        }
        if (at < kRdma0) {
            ++writes;
            late += scanning;
        }
        r[at] = v;
    }
    uint32_t pixel(uint32_t address) const {
        CHECK(address >= kBase && address + 4u <= kBase + memory.size() && address % 4u == 0u);
        uint32_t v;
        std::memcpy(&v, &memory[address - kBase], 4u);
        return v;
    }
    // What the panel shows.
    std::vector<uint32_t> scan() const {
        std::vector<uint32_t> out(kPanelWidth * kPanelHeight, 0xFF000000u);
        const auto layer = [&](uint32_t ovl, uint32_t n) {
            if (!(r[ovl + kOvlLayers] >> n & 1u)) return;
            const uint32_t con = r[ovl + ovl_con(n)], size = r[ovl + ovl_size(n)], offset = r[ovl + ovl_offset(n)];
            const uint32_t pitch = r[ovl + ovl_pitch(n)] & 0xFFFFu, w = size & 0xFFFFu, h = size >> 16;
            const uint32_t x0 = offset & 0xFFFFu, y0 = offset >> 16;
            CHECK((con & kConFormat) == kConArgb8888 && w && h && x0 + w <= kPanelWidth && y0 + h <= kPanelHeight);
            if (ovl == kOvl0) CHECK(r[ovl + ovl_fetch(n)] == 1u && r[ovl + ovl_fetch_priority(n)] == kFetchPriority);
            const bool blend = (con & kConBlend) && !(r[ovl + ovl_pitch(n)] & kPitchIgnoreAlpha);
            for (uint32_t y = 0; y < h; ++y)
                for (uint32_t x = 0; x < w; ++x) {
                    const uint32_t s = pixel(r[ovl + ovl_address(n)] + y * pitch + x * 4u), a = blend ? s >> 24 : 255u;
                    uint32_t &d = out[(y0 + y) * kPanelWidth + x0 + x];
                    uint32_t v = 0xFF000000u;
                    for (unsigned c = 0; c < 24; c += 8)
                        v |= ((s >> c & 255u) * a + (d >> c & 255u) * (255u - a) + 127u) / 255u << c;
                    d = v;
                }
        };
        layer(kOvl0_2l, 0u);
        layer(kOvl0, 3u);
        return out;
    }
};

using Picture = std::vector<uint32_t>; // landscape

std::vector<uint32_t> turned(const Picture &p, uint32_t w, uint32_t h) {
    std::vector<uint32_t> out(p.size());
    for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x)
            out[x * h + (h - 1 - y)] = p[y * w + x];
    return out;
}

void copy(Model &m, uint32_t buffer, const Picture &p, const Damage &d) {
    const rotation r{p.data(), &m.memory[kBufferAt[buffer]], kWidth * 4u, kPanelPitch, kWidth, kHeight};
    for (uint32_t i = 0; i < d.count; ++i)
        rotate_rect(&r, uint32_t(d.rects[i].x), uint32_t(d.rects[i].y), uint32_t(d.rects[i].width),
                    uint32_t(d.rects[i].height));
}

void test_geometry() {
    const Rect a = to_panel({0, 0, 1, 1}), b = to_panel({1333, 749, 1, 1}), c = to_panel({10, 20, 300, 200});
    CHECK(a.x == 749 && a.y == 0 && b.x == 0 && b.y == 1333);
    CHECK(c.x == 750 - 20 - 200 && c.y == 10 && c.width == 200 && c.height == 300);
    const Rect e = clip({-5, -5, 10, 10}, 100, 100), f = clip({95, 0, INT32_MAX, INT32_MAX}, 100, 100);
    CHECK(e.x == 0 && e.width == 5 && f.width == 5 && f.height == 100);
    CHECK(!clip({INT32_MIN, 0, INT32_MAX, 5}, 100, 100).width && !clip({0, 0, -1, 5}, 100, 100).width);
}

void test_damage() {
    std::mt19937 rng(1);
    std::vector<uint8_t> want(kWidth * kHeight);
    for (int round = 0; round < 200; ++round) {
        Damage d;
        std::fill(want.begin(), want.end(), 0);
        for (unsigned n = 1u + rng() % 12u; n; --n) {
            const Rect r{int32_t(rng() % 1500u) - 80, int32_t(rng() % 900u) - 80, int32_t(rng() % 200u) - 10,
                         int32_t(rng() % 200u) - 10};
            d.add(r);
            const Rect k = clip(r, int32_t(kWidth), int32_t(kHeight));
            for (int32_t y = k.y; y < k.y + k.height; ++y)
                std::memset(&want[uint32_t(y) * kWidth + uint32_t(k.x)], 1, size_t(k.width));
        }
        CHECK(d.count <= Damage::kRects);
        for (uint32_t i = 0; i < d.count; ++i) {
            const Rect k = d.rects[i];
            CHECK(k.fits(kWidth, kHeight));
            for (int32_t y = k.y; y < k.y + k.height; ++y)
                std::memset(&want[uint32_t(y) * kWidth + uint32_t(k.x)], 0, size_t(k.width));
        }
        CHECK(std::find(want.begin(), want.end(), 1) == want.end()); // nothing forgotten
    }
    Damage d;
    d.add({0, 0, 10, 10});
    d.add({100, 100, 10, 10});
    CHECK(d.count == 2u && d.pixels() == 200); // far apart: not joined
    d.add({2, 2, 3, 3});
    CHECK(d.count == 2u);
    d.all();
    d.add({5, 5, 5, 5});
    CHECK(d.count == 1u && d.pixels() == int64_t(kWidth) * kHeight);
}

void test_swap_record() {
    const SwapLayout at{0x830u, 0xD8u, 0xDCu, 0xECu, 0x14Cu, 0x18Cu, 0x190u, 0x2D8u, 0x32Cu, 0x3B4u, 0x3BEu}; // 26C91
    uint32_t w[0x830 / 4]{};
    w[0] = 5u, w[1] = 1u;
    w[0xD8 / 4] = 77u;
    w[0xDC / 4] = 11u, w[0xE0 / 4] = 12u;
    for (uint32_t i = 0; i < 4; ++i)
        w[0xEC / 4 + 4 + i] = 20u + i, w[0x14C / 4 + 4 + i] = 30u + i, w[0x2D8 / 4 + i] = 40u + i;
    w[0x18C / 4] = 3u;
    w[0x190 / 4] = 1u;
    w[0x32C / 4] = 1u;
    Swap s;
    CHECK(Swap::read(w, sizeof(w), at, s));
    CHECK(s.id == 77u && s.requested == 0x100000005u && s.desktop.changed && s.desktop.surface == 0u);
    CHECK(s.cursor.changed && s.cursor.surface == 12u && s.cursor.source.x == 20 && s.cursor.destination.height == 33);
    CHECK(s.has_dirty && s.dirty.width == 42 && !s.other_layers);
    const uint64_t nits = 0x4062C00000000000u; // 150, where IOMobileFramebufferSwapSetBrightness puts it
    std::memcpy(reinterpret_cast<uint8_t *>(w) + 0x3BE, &nits, sizeof(nits));
    CHECK(Swap::read(w, sizeof(w), at, s) && s.brightness == 0u);
    reinterpret_cast<uint8_t *>(w)[0x3B4] = 1u;
    CHECK(Swap::read(w, sizeof(w), at, s) && s.brightness == nits);
    CHECK(!Swap::read(w, 0x6E0u, at, s) && !Swap::read(nullptr, 0x830u, at, s));
}

void test_cursor_picture() {
    static CursorPicture c{};
    const uint32_t p[4] = {1u, 2u, 3u, 4u};
    const Image image{reinterpret_cast<const uint8_t *>(p), 2u, 2u, 8u, 16u};
    CHECK(c.draw(image, {0, 0, 2, 2}, 4, 2) == CursorPicture::changed && c.width == 4 && c.height == 2);
    CHECK(c.pixels[0] == 1u && c.pixels[1] == 1u && c.pixels[2] == 2u && c.pixels[kCursorSide + 3u] == 4u);
    CHECK(c.draw(image, {0, 0, 2, 2}, 4, 2) == CursorPicture::same);
    CHECK(c.draw(image, {1, 0, 2, 2}, 4, 2) == CursorPicture::refused); // outside its surface
    CHECK(c.draw({image.pixels, 2u, 2u, 8u, 15u}, {0, 0, 2, 2}, 2, 2) == CursorPicture::refused);
    CHECK(c.draw(image, {0, 0, 2, 2}, 100000, 100000) == CursorPicture::changed && c.width == int32_t(kCursorSide));
}

void test_half_table() {
    static HalfTable t;
    t.fill();
    const auto as_float = [](uint32_t h) {
        const int e = int(h >> 10), m = int(h & 1023u);
        return e ? std::ldexp(double(1024 + m), e - 25) : std::ldexp(double(m), -24);
    };
    for (uint32_t h = 0; h <= HalfTable::kOne; ++h)
        CHECK(std::abs(double(t.channel(h)) - as_float(h) * 255.0) <= 0.502);
    CHECK(t.channel(0x3C01u) == 255u && t.channel(0x7C00u) == 255u && t.channel(0x8000u) == 0u && t.channel(0xBC00u) == 0u);
    CHECK(t.pixel(0x3C00000000003C00ull) == 0xFFFF0000u); // red alone
}

void test_last_picture(bool half) {
    std::mt19937 rng(3);
    static HalfTable table;
    table.fill();
    std::vector<uint64_t> kept(kWidth * kHeight / 2), halves(kWidth * kHeight), source((kWidth + 10u) * kHeight);
    const uint32_t words = half ? 2u : 1u; // a pixel
    auto *s = reinterpret_cast<uint32_t *>(source.data()), *k = reinterpret_cast<uint32_t *>(kept.data());
    LastPicture last{k, halves.data(), &table};
    const Rect all{0, 0, int32_t(kWidth), int32_t(kHeight)};
    const auto row = [&](int32_t y) { return s + uint32_t(y) * (kWidth + 10u) * words; };
    const auto shown = [&](uint32_t x, uint32_t y) {
        if (!half) return row(int32_t(y))[x];
        uint64_t v;
        std::memcpy(&v, row(int32_t(y)) + 2u * x, 8u);
        return table.pixel(v);
    };
    CHECK(last.update(all, half, row).count == (half ? 1u : 0u)); // the first half-float picture is converted whole
    for (int round = 0; round < 60; ++round) {
        std::vector<uint8_t> want(kWidth * kHeight);
        for (unsigned n = 1u + rng() % 5u; n; --n) {
            const uint32_t x = rng() % kWidth, y = rng() % kHeight;
            for (uint32_t j = y; j < std::min(kHeight, y + 1u + rng() % 30u); ++j)
                for (uint32_t i = x; i < std::min(kWidth, x + 1u + rng() % 60u); ++i) {
                    row(int32_t(j))[i * words] ^= half ? 0x100u * (1u + rng() % 9u) : 1u + rng() % 9u;
                    want[j * kWidth + i] = shown(i, j) != k[j * kWidth + i];
                }
        }
        const Damage d = last.update(all, half, row);
        for (uint32_t y = 0; y < kHeight; ++y)
            for (uint32_t x = 0; x < kWidth; ++x)
                CHECK(k[y * kWidth + x] == shown(x, y));
        for (uint32_t i = 0; i < d.count; ++i)
            for (int32_t y = d.rects[i].y; y < d.rects[i].y + d.rects[i].height; ++y)
                std::memset(&want[uint32_t(y) * kWidth + uint32_t(d.rects[i].x)], 0, size_t(d.rects[i].width));
        CHECK(std::find(want.begin(), want.end(), 1) == want.end());
        CHECK(!last.update(all, half, row).count);
    }
    row(100)[333 * words] ^= 1u; // one pixel: a tiny rectangle
    row(500)[333 * words] ^= 1u; // outside of what is looked at
    const Damage d = last.update({0, 0, int32_t(kWidth), 200}, half, row);
    CHECK(d.count == 1u && d.pixels() <= 2 && d.rects[0].y == 100 && d.rects[0].x == (half ? 333 : 332));
    CHECK(last.update(all, half, row).count == 1u);
    if (half) { // after a picture of the other kind everything counts again
        std::vector<uint64_t> plain(kWidth / 2);
        (void)last.update(all, false, [&](int32_t) { return plain.data(); });
        CHECK(last.update({0, 0, 1, 1}, true, row).pixels() == int64_t(kWidth) * kHeight);
    }
}

void test_gaps() {
    Model m;
    Scanout<Model> s;
    s.hw = &m;
    s.base = kBase;
    const auto frame = [&] {
        m.r[kRdma0 + kRdmaIntStatus] |= kFrameEnd;
        CHECK(s.frame_ended());
        (void)s.commit();
    };
    const auto shown_after = [&](unsigned refreshes) {
        for (unsigned i = 1u; i < refreshes; ++i)
            frame();
        s.flip(s.free_buffer());
        frame();
    };
    const auto are = [&](uint64_t a, uint64_t b, uint64_t c, uint64_t d) {
        return s.gaps[0] == a && s.gaps[1] == b && s.gaps[2] == c && s.gaps[3] == d;
    };
    shown_after(3u);
    CHECK(are(0u, 0u, 0u, 0u)); // nothing before the first one
    for (const unsigned n : {1u, 2u, 2u, 3u, 4u, 5u, 1000u, 1u})
        shown_after(n);
    CHECK(are(2u, 2u, 1u, 3u));
    s.flip(s.free_buffer());
    CHECK(s.commit() && are(2u, 2u, 1u, 3u)); // no frame has ended since: no measure
    shown_after(2u);
    CHECK(are(2u, 3u, 1u, 3u) && s.flips == 11u);
}

// When was each swap on the glass? Times are the ends of frames, 100 apart; a swap is shown by the frame after its picture was copied.
void test_swap_times() {
    struct Shown {
        uint32_t id;
        uint64_t time;
    };
    using Times = SwapTimes<Shown>;
    Times::Entry list[Times::kMost];
    Times t{list, 0u};
    Shown s{};
    CHECK(!t.frame_ended(100u) && !t.ready() && !t.take(s)); // a still screen: nothing to tell
    t.add({1u, 0u}, true);
    CHECK(!t.frame_ended(200u) && !t.ready()); // the GPU still copies the picture: this frame does not show it
    t.copied();
    CHECK(!t.ready() && t.frame_ended(300u) && t.ready());
    CHECK(!t.frame_ended(400u)); // told late, but with the right time
    t.add({2u, 0u}, true);
    CHECK(t.take(s) && s.id == 1u && s.time == 300u && !t.take(s));
    t.add({3u, 0u}, false); // the pointer moves meanwhile: shown at once, told in turn
    CHECK(t.frame_ended(500u) && !t.take(s));
    t.copied();
    CHECK(t.frame_ended(600u) && t.take(s) && s.id == 2u && s.time == 600u && t.take(s) && s.id == 3u && s.time == 500u && !t.take(s));
    // One picture for each frame, copied in the middle of it, told one frame late: the times have the display's own pace.
    uint64_t last = 0u;
    for (uint32_t i = 0u; i < 100u; ++i) {
        t.add({10u + i, 0u}, true);
        t.copied();
        CHECK(t.frame_ended(1000u + i * 100u));
        if (!i) continue;
        CHECK(t.take(s) && s.id == 9u + i && (!last || s.time == last + 100u));
        last = s.time;
    }
    CHECK(t.take(s) && s.id == 109u && !t.count);
    // The display is off: the oldest are forgotten, the others stay in order.
    for (uint32_t i = 1u; i <= Times::kMost + 5u; ++i)
        t.add({i, 0u}, false);
    CHECK(t.count == Times::kMost && t.frame_ended(20000u));
    for (uint32_t i = 6u; i <= Times::kMost + 5u; ++i)
        CHECK(t.take(s) && s.id == i && s.time == 20000u);
    CHECK(!t.take(s));
}

void test_scanout() {
    Model m;
    Scanout<Model> s;
    s.hw = &m;
    s.base = kBase;
    CHECK(s.usable());
    m.r[kOvl0_2l + ovl_size(0u)] ^= 1u;
    CHECK(!s.usable());
    m.r[kOvl0_2l + ovl_size(0u)] ^= 1u;
    s.interrupt_on();
    CHECK(m.r[kRdma0 + kRdmaIntEnable] == kFrameEnd);
    CHECK(!s.frame_ended()); // somebody else's interrupt

    std::mt19937 rng(7);
    Picture desktop(kWidth * kHeight), cursor;
    for (auto &p : desktop)
        p = rng(); // any alpha: the desktop is opaque all the same
    Damage missed[kBuffers];
    for (auto &d : missed)
        d.all();
    static CursorPicture shape{};
    unsigned moves = 0, moves_only = 0;

    const auto frame = [&](bool flipped_wanted) { // one frame is read, then its end is signalled
        m.scanning = true;
        const auto before = m.scan();
        m.scanning = false;
        m.r[kRdma0 + kRdmaIntStatus] |= kFrameEnd | 3u;
        CHECK(s.frame_ended() && !m.r[kRdma0 + kRdmaIntStatus]);
        CHECK(s.commit() == flipped_wanted);
        return before;
    };

    CHECK(m.r[kOvl0_2l + ovl_address(0u)] == kBase + kConsoleAt); // untouched so far
    CHECK(!m.writes);
    for (int step = 0; step < 250; ++step) {
        const bool draw = step == 0 || rng() % 3u == 0u, move = rng() % 2u == 0u, reshape = step == 0 || rng() % 20u == 0u;
        if (draw) {
            Damage d;
            for (unsigned n = 1u + rng() % 3u; n; --n) {
                const Rect r = clip({int32_t(rng() % kWidth), int32_t(rng() % kHeight), int32_t(1u + rng() % 90u),
                                     int32_t(1u + rng() % 90u)}, int32_t(kWidth), int32_t(kHeight));
                for (int32_t y = r.y; y < r.y + r.height; ++y)
                    for (int32_t x = r.x; x < r.x + r.width; ++x)
                        desktop[uint32_t(y) * kWidth + uint32_t(x)] = rng();
                d.add(r);
            }
            for (auto &b : missed)
                b.join(d);
            const int32_t b = s.free_buffer();
            CHECK(b >= 0 && b != s.front); // never the one on screen
            copy(m, uint32_t(b), desktop, missed[b]);
            missed[b] = Damage{};
            s.flip(b);
            CHECK(s.free_buffer() < 0);
        }
        Cursor c = s.cursor_next;
        if (reshape) {
            const uint32_t w = 1u + rng() % 128u, h = 1u + rng() % 128u;
            cursor.resize(w * h);
            for (auto &p : cursor)
                p = rng();
            const Image image{reinterpret_cast<const uint8_t *>(cursor.data()), w, h, w * 4u, w * h * 4u};
            CHECK(shape.draw(image, {0, 0, int32_t(w), int32_t(h)}, int32_t(w), int32_t(h)) != CursorPicture::refused);
            c.bank = s.free_bank();
            CHECK(c.bank < kCursorBanks && c.bank != s.cursor_now.bank);
            const rotation r{shape.pixels, &m.memory[c.bank * kBufferStep + kCursorAt], kCursorPitch, kCursorPitch, w, h};
            rotate_rect(&r, 0u, 0u, w, h);
            c.rect.width = int32_t(w), c.rect.height = int32_t(h);
        }
        if (move || reshape) {
            c.rect.x = int32_t(rng() % 1600u) - 140; // also half and fully outside
            c.rect.y = int32_t(rng() % 1000u) - 140;
            c.visible = rng() % 10u != 0u;
            ++moves;
        }
        s.cursor_next = c;
        const uint32_t address = m.r[kOvl0_2l + ovl_address(0u)];
        (void)frame(draw);
        if (!draw) {
            CHECK(m.r[kOvl0_2l + ovl_address(0u)] == address); // moving the pointer leaves the desktop alone
            moves_only += move || reshape;
        }
        // The next frame shows exactly the desktop with the cursor on it.
        Picture want = desktop;
        if (c.visible)
            for (int32_t y = 0; y < c.rect.height; ++y)
                for (int32_t x = 0; x < c.rect.width; ++x) {
                    const int32_t px = c.rect.x + x, py = c.rect.y + y;
                    if (px < 0 || py < 0 || px >= int32_t(kWidth) || py >= int32_t(kHeight)) continue;
                    const uint32_t q = cursor[uint32_t(y * c.rect.width + x)], a = q >> 24;
                    uint32_t &d = want[uint32_t(py) * kWidth + uint32_t(px)], v = 0xFF000000u;
                    for (unsigned k = 0; k < 24; k += 8)
                        v |= ((q >> k & 255u) * a + (d >> k & 255u) * (255u - a) + 127u) / 255u << k;
                    d = v;
                }
        for (auto &p : want)
            p |= 0xFF000000u;
        CHECK(m.scan() == turned(want, kWidth, kHeight));
    }
    CHECK(!m.late && moves > 60u && moves_only > 30u && s.frames == 250u);

    // Nothing new: no register is written.
    const unsigned writes = m.writes;
    (void)frame(false);
    CHECK(m.writes == writes);

    // Off and on: black without a cursor, then everything as before.
    s.cursor_next.visible = true;
    s.cursor_next.rect.x = s.cursor_next.rect.y = 10;
    (void)frame(false);
    const auto shown = m.scan();
    s.on_next = false;
    (void)frame(false);
    for (uint32_t p : m.scan())
        CHECK(p == 0xFF000000u);
    s.on_next = true;
    (void)frame(false);
    CHECK(m.scan() == shown);

    s.flip(kConsoleBuffer);
    (void)frame(true);
    CHECK(m.r[kOvl0_2l + ovl_address(0u)] == kBase + kConsoleAt && s.free_buffer() == 0);

    m.r[kRdma0 + kRdmaIntStatus] = kUnderflow;
    CHECK(!s.frame_ended() && s.underflows == 1u);
}

} // namespace

static void test_frame_rest() {
    using Look = FrameRest::Look;
    FrameRest r;
    CHECK(r.look(true, true, true) == Look::Nothing); /* not allowed */
    CHECK(r.look(true, false, true) == Look::Stopped);
    r.allow(true);
    CHECK(r.look(false, true, true) == Look::Nothing); /* there was work */
    CHECK(r.look(true, true, false) == Look::Nothing); /* the display is on, or somebody waits */
    CHECK(!r.needed());
    CHECK(r.look(true, false, true) == Look::Stopped); /* a dead interrupt is found before it is switched off */
    CHECK(r.look(true, true, true) == Look::SwitchOff);
    CHECK(r.look(true, false, true) == Look::Nothing); /* no frames now, and that is no fault */
    CHECK(r.look(true, false, true) == Look::Nothing);
    CHECK(r.needed() && !r.needed());                   /* on again, once */
    CHECK(r.look(true, false, false) == Look::Nothing); /* it was off for a part of this wait */
    CHECK(r.look(true, false, false) == Look::Stopped); /* and for none of this one */
    CHECK(r.look(true, true, true) == Look::SwitchOff);
    CHECK(r.needed());
    CHECK(r.look(true, true, true) == Look::SwitchOff); /* off, on and off again within a wait */
    r.allow(false);
    CHECK(r.needed());
    CHECK(r.look(true, true, true) == Look::Nothing);
}

int main() {
    test_frame_rest();
    test_geometry();
    test_damage();
    test_swap_record();
    test_cursor_picture();
    test_half_table();
    test_last_picture(false);
    test_last_picture(true);
    test_gaps();
    test_swap_times();
    test_scanout();
    std::puts("mt6893 display: PASS");
}
