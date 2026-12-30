// SPDX-License-Identifier: MIT
/* Host unit test of the Retroid Pocket 4 Pro's trackpad for two and more fingers: its reports, and which touches go to it. */
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <vector>

#include "mt6893_trackpad_proto.hpp"

using namespace malum::mt6893_touch;

#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                             \
            std::exit(1);                                                                                    \
        }                                                                                                    \
    } while (0)

/* A finger of a frame, as macOS takes it apart. */
struct Seen {
    int x, y, number, slot, stage;
};
static int signed13(int v) {
    return (v & 0x1FFF) - ((v & 0x1000) << 1);
}
static std::vector<Seen> fingers(const TrackpadFrame &f) {
    CHECK(f.bytes >= kFrameHead && (f.bytes - kFrameHead) % kFingerBytes == 0u && f.data[0] == 0x31u);
    std::vector<Seen> out;
    for (uint32_t at = kFrameHead; at < f.bytes; at += kFingerBytes) {
        const uint8_t *p = f.data + at;
        out.push_back({2 * signed13(p[0] | p[1] << 8),
                       2 * signed13(p[1] >> 5 | p[2] << 3 | p[3] << 11) + 5000, p[3] >> 2 & 7, p[8] & 15,
                       p[3] >> 5});
    }
    return out;
}

static void test_places() {
    for (uint32_t q = 0u; q < 4u; ++q) {
        const Surface s = surface(q);
        CHECK(s.width == (q % 2u ? 5850 : 10405) && s.height == (q % 2u ? 10405 : 5850));
        for (const Vector v :
             {Vector{0, 0}, Vector{749, 0}, Vector{0, 1333}, Vector{749, 1333}, Vector{375, 667}}) {
            TrackpadFrame f = {kFrameHead + kFingerBytes, {0x31u}};
            put_finger(f.data + kFrameHead, 0u, kTouches, v, q);
            const Vector p = place(v, q);
            const Seen a = fingers(f)[0];
            /* from the middle and the lower edge, to 0.1 mm */
            CHECK(std::abs(a.x - (p.x * s.width / picture_size(q).x - s.width / 2)) < 10);
            CHECK(std::abs(a.y - (s.height - p.y * s.height / picture_size(q).y)) < 14);
            CHECK(a.number == 2 && a.slot == 1 && a.stage == kTouches);
        }
    }
}

static void test_properties() {
    uint8_t p[kPropertyBytes];
    CHECK(property(0xD9u, 0u, p) == 17u && p[0] == 0xD9u && (p[1] | p[2] << 8) == 10405 &&
          (p[5] | p[6] << 8) == 5850);
    CHECK(static_cast<int16_t>(p[9] | p[10] << 8) == -5202 && (p[13] | p[14] << 8) == 5202);
    CHECK(property(0xD9u, 1u, p) == 17u && (p[1] | p[2] << 8) == 5850);
    CHECK(property(0xD3u, 0u, p) == 6u && property(0xD0u, 0u, p) == 9u && property(0xD1u, 0u, p) == 2u &&
          property(0x7Fu, 0u, p) == 5u);
    CHECK(property(0xA1u, 0u, p) == 0u && property(0u, 0u, p) == 0u);
}

/* Fingers over time, a step every 8 ms, a frame of the chip every second step. */
struct Play {
    std::vector<TouchReport> mouse; /* what changes */
    std::vector<std::vector<Seen>> pad;
    uint32_t presses = 0u, seconds = 0u;
    size_t mouse_before_pad = 0u; /* reports of the mouse before the first frame */
};
static Play play(const std::function<Touches(uint32_t)> &touches, uint32_t ms, bool trackpad = true,
                 uint32_t silent_at = ~0u) {
    Hand hand(0u, trackpad);
    Play out;
    uint8_t before = 0u;
    uint32_t last_time = 0u;
    for (uint32_t now = 0u; now < ms; now += 8u) {
        const TouchReport r =
            now >= silent_at ? hand.release(now) : hand.update(now, touches(now & ~15u), now % 16u == 0u);
        CHECK((r.bits & (kPressed | kSecondary)) != (kPressed | kSecondary));
        CHECK((before & (kPressed | kSecondary)) == 0u || (r.bits & kInRange) != 0u);
        out.presses += (r.bits & ~before & kPressed) != 0u;
        out.seconds += (r.bits & ~before & kSecondary) != 0u;
        before = r.bits;
        if (out.mouse.empty() || !(out.mouse.back() == r)) out.mouse.push_back(r);
        const TrackpadFrame &f = hand.frame();
        if (f.bytes == 0u) continue;
        CHECK((r.bits & (kPressed | kSecondary)) == 0u); /* never both at once */
        if (out.pad.empty()) out.mouse_before_pad = out.mouse.size();
        const uint32_t time = f.data[1] >> 3 | f.data[2] << 5 | f.data[3] << 13;
        CHECK(time == now && (out.pad.empty() || (time > last_time && time - last_time <= 24u)));
        last_time = time;
        out.pad.push_back(fingers(f));
    }
    CHECK(before == 0u && (out.pad.empty() || out.pad.back().empty()));
    return out;
}
static Touches several(std::initializer_list<Vector> at) {
    Touches t = {};
    for (const Vector v : at) {
        t.finger[t.count] = {true, static_cast<uint8_t>(t.count + 1u), v};
        ++t.count;
    }
    return t;
}

static void test_scroll() {
    /* The second finger lands 48 ms after the first, which has moved already; the first one is lifted first. */
    const auto scroll = [](uint32_t t) {
        const int y = 300 + static_cast<int>(t) / 2;
        if (t < 48u) return several({{400, y}});
        if (t < 500u) return several({{400, y}, {400, y + 200}});
        if (t < 548u) {
            Touches one = several({{400, y}, {400, y + 200}});
            one.finger[0] = one.finger[1];
            one.count = 1u;
            return one;
        }
        return Touches{};
    };
    const Play p = play(scroll, 1000u);
    CHECK(p.presses == 0u && p.seconds == 0u);
    /* The pointer waits between the fingers before the first frame, and does not move until they are up. */
    CHECK(p.mouse_before_pad == 2u || p.mouse_before_pad == 3u);
    CHECK(p.mouse[p.mouse_before_pad - 1u] == touch_report(kInRange, {400, 300 + 24 + 100}, 0u));
    CHECK(p.mouse.size() == p.mouse_before_pad + 1u && p.mouse.back().bits == 0u);
    CHECK(p.pad.size() > 20u);
    for (const Seen &s : p.pad.front())
        CHECK(s.stage == kLands);
    const size_t n = p.pad.size();
    CHECK(p.pad[n - 1u].empty() && p.pad[n - 2u][0].stage == kGone && p.pad[n - 3u][1].stage == kLeaves);
    for (size_t i = 1u; i + 3u < n; ++i)
        for (size_t k = 0u; k < 2u; ++k) {
            CHECK(p.pad[i].size() == 2u && p.pad[i][k].stage == kTouches);
            CHECK(p.pad[i][k].x >= p.pad[i - 1u][k].x && p.pad[i][k].number == p.pad[0][k].number);
        }
    /* 0.5 pixels a ms from 48 to 500 ms, 0.078 mm a pixel, less than a frame lost */
    CHECK(std::abs(p.pad[n - 3u][0].x - p.pad[0][0].x - 226 * 78 / 10) < 80);
    /* Two fingers that rest are still reported, without news from the chip. */
    CHECK(play([](uint32_t t) { return t < 800u ? several({{100, 100}, {100, 400}}) : Touches{}; }, 1200u)
              .pad.size() > 30u);
}

static void test_clicks() {
    const auto tap = [](uint32_t fingers, uint32_t ms) {
        return [=](uint32_t t) {
            Touches s = several({{300, 300}, {302, 700}, {304, 900}});
            s.count = fingers;
            return t < ms ? s : Touches{};
        };
    };
    Play p = play(tap(2u, 100u), 500u);
    CHECK(p.presses == 0u && p.seconds == 1u && p.pad.empty());
    CHECK(p.mouse[1] == touch_report(kInRange | kSecondary, {301, 500}, 0u));
    p = play(tap(2u, 400u), 800u); /* rested too long */
    CHECK(p.presses == 0u && p.seconds == 0u && !p.pad.empty());
    p = play(tap(3u, 100u), 500u); /* macOS's to decide */
    CHECK(p.presses == 0u && p.seconds == 0u && p.pad[0].size() == 3u);
    /* The chip goes silent: up, and no click. */
    p = play(tap(2u, 10000u), 600u, true, 100u);
    CHECK(p.presses == 0u && p.seconds == 0u);
    p = play(tap(2u, 10000u), 1000u, true, 600u);
    CHECK(p.seconds == 0u && !p.pad.empty());
}

static void test_one_finger() {
    /* Without the trackpad, or with one finger: a tap, a drag and a rest, as ever. */
    for (const bool trackpad : {false, true}) {
        const auto one = [&](uint32_t down_ms, int speed) {
            return play(
                [=](uint32_t t) {
                    return t < down_ms ? several({{300, 200 + speed * static_cast<int>(t)}}) : Touches{};
                },
                down_ms + 200u, trackpad);
        };
        CHECK(one(100u, 0).presses == 1u && one(400u, 2).presses == 1u && one(40u, 2).presses == 1u);
        CHECK(one(800u, 0).seconds == 1u && one(800u, 0).presses == 0u && one(400u, 2).pad.empty());
    }
    /* Fingers that land during a drag do not disturb it, and the one that stays is no new touch. */
    const Play p = play(
        [](uint32_t t) {
            Touches s = several({{300, 200 + static_cast<int>(t)}, {600, 1000}});
            if (t < 200u) s.count = 1u;
            if (t >= 400u) s.finger[0] = s.finger[1], s.count = 1u;
            return t < 700u ? s : Touches{};
        },
        1000u);
    CHECK(p.presses == 1u && p.seconds == 0u && p.pad.empty());
    CHECK(p.mouse[p.mouse.size() - 2u].bits == kInRange); /* up where the drag ended, then gone */
    CHECK(p.mouse[p.mouse.size() - 2u] == touch_report(kInRange, {300, 200 + 384}, 0u));
    /* A tap, then at once two fingers: a click, then the gesture. */
    const Play q = play(
        [](uint32_t t) {
            const int y = 300 + static_cast<int>(t);
            return t < 48u    ? several({{300, 300}})
                   : t < 64u  ? Touches{}
                   : t < 400u ? several({{300, y}, {300, y + 300}})
                              : Touches{};
        },
        700u);
    CHECK(q.presses == 1u && q.seconds == 0u && q.pad.size() > 10u);
}

static void test_fingers_come_and_go() {
    /* Three, one is lifted, it comes back with the same number: every place of the frames has a whole life. */
    const Play p = play(
        [](uint32_t t) {
            Touches s = several({{300, 300}, {300, 600}, {300, 900}});
            if (t < 100u || (t >= 200u && t < 300u)) s.count = 2u;
            return t < 500u ? s : Touches{};
        },
        800u);
    int stage[16] = {}, lands = 0;
    for (const auto &frame : p.pad)
        for (const Seen &s : frame) {
            const int was = stage[s.slot];
            CHECK(s.stage == kLands     ? was == 0 || was == kGone
                  : s.stage == kTouches ? was == kLands || was == kTouches
                  : s.stage == kLeaves  ? was == kTouches || was == kLands
                                        : was == kLeaves);
            stage[s.slot] = s.stage;
            lands += s.stage == kLands;
        }
    CHECK(lands == 4);
}

int main() {
    test_places();
    test_properties();
    test_scroll();
    test_clicks();
    test_one_finger();
    test_fingers_come_and_go();
    return 0;
}
