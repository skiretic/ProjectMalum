// SPDX-License-Identifier: MIT
/* Host unit test of the Retroid Pocket 4 Pro's touch frames, one-finger gestures, touch reports and volume keys. */
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "mt6893_touch_proto.hpp"

using namespace malum::mt6893_touch;

#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                             \
            std::exit(1);                                                                                    \
        }                                                                                                    \
    } while (0)

using Frame = uint8_t[kFrameBytes];

static void make(Frame &f, int panel_x, int y, int finger = 1, int state = 3, int fingers = 1) {
    const int x = 749 - panel_x;
    const Frame made = {static_cast<uint8_t>(finger << 4 | state << 1),
                        static_cast<uint8_t>(x >> 4),
                        static_cast<uint8_t>(y >> 4),
                        static_cast<uint8_t>((x & 15) << 4 | (y & 15)),
                        40u,
                        static_cast<uint8_t>(fingers),
                        0xABu};
    std::memcpy(f, made, sizeof(f));
}

/* The first finger; as the driver, which keeps the last touch if a frame is refused. */
static bool decode(const Frame &f, Touch &t) {
    Touches all = {};
    if (!decode_frame(f, sizeof(f), all)) return false;
    t = all.first();
    return true;
}

static void test_frames() {
    Frame f;
    Touch t = {};
    for (const Vector v :
         {Vector{0, 0}, Vector{749, 0}, Vector{0, 1333}, Vector{749, 1333}, Vector{734, 56}}) {
        make(f, v.x, v.y);
        CHECK(decode(f, t) && t.down && t.finger == 1u && t.at.x == v.x && t.at.y == v.y);
    }
    make(f, 100, 200, 2, 0);
    CHECK(decode(f, t) && !t.down);
    make(f, 100, 200, 1, 3, 0x80); /* the top bit is no finger */
    CHECK(decode(f, t) && !t.down);

    const Touch before = t = {true, 3u, {5, 6}};
    const auto refused = [&] {
        return !decode(f, t) && t.down == before.down && t.at.x == before.at.x && t.finger == before.finger;
    };
    make(f, 100, 200), f[6] = 0u;
    CHECK(refused());
    make(f, 100, 200), f[0] = 0xABu;
    CHECK(refused());
    make(f, 100, 200, 1, 3, 6);
    CHECK(refused());
    make(f, 100, 1334);
    CHECK(refused());
    make(f, -1, 200);
    CHECK(refused());
    std::memset(f, 0xFF, sizeof(f)), f[6] = 0xABu;
    CHECK(refused());
}

static void test_several_fingers() {
    uint8_t f[kLongFrameBytes] = {};
    const auto fill = [&](int fingers) {
        std::memset(f, 0, sizeof(f));
        for (int i = 0; i < fingers; ++i) {
            Frame one;
            make(one, 100 + 50 * i, 300 + 200 * i, i + 1);
            std::memcpy(f + (i == 0 ? 0 : 5 * i + 2), one, 5u);
        }
        f[5] = static_cast<uint8_t>(fingers), f[6] = f[5 * fingers + 2] = 0xABu;
    };
    for (int n = 2; n <= 5; ++n) {
        fill(n);
        const uint32_t bytes = static_cast<uint32_t>(5 * n + 3);
        Touches t = {};
        CHECK(frame_bytes(f) == bytes && decode_frame(f, bytes, t) && t.count == static_cast<uint32_t>(n));
        for (int i = 0; i < n; ++i)
            CHECK(t.finger[i].down && t.finger[i].finger == i + 1 && t.finger[i].at.x == 100 + 50 * i &&
                  t.finger[i].at.y == 300 + 200 * i);
        CHECK(!decode_frame(f, bytes - 1u, t) && !decode_frame(f, kFrameBytes, t));
        f[bytes - 1u] = 0u;
        CHECK(!decode_frame(f, sizeof(f), t) && t.count == static_cast<uint32_t>(n));
    }
    Touches t = {};
    fill(3);
    f[7] = 2 << 4; /* the second one is being lifted */
    CHECK(decode_frame(f, sizeof(f), t) && t.count == 2u && t.finger[1].finger == 3u && !t.of(2u).down);
    f[7] = 1 << 4 | 6; /* the same number twice */
    CHECK(decode_frame(f, sizeof(f), t) && t.count == 2u && t.of(1u).at.x == 100);
    CHECK(frame_bytes((const uint8_t[]){0, 0, 0, 0, 0, 0xFF, 0xAB}) == kFrameBytes);
}

static void test_commands() {
    const uint8_t firmware[] = {0xA0u, 0x01u, 0xAAu}, longer[] = {0xD0u, 0x00u, 0xABu, 0x00u},
                  other[] = {0xD1u, 0x02u};
    CHECK(!write_allowed(firmware, 3u) && !write_allowed(firmware, 2u) && !write_allowed(longer, 4u));
    CHECK(!write_allowed(other, 2u) && !write_allowed(kAcknowledge, 1u) && !write_allowed(kAcknowledge, 0u));
    CHECK(write_allowed(kAcknowledge, 3u) && write_allowed(kFrameRegister, 2u) &&
          write_allowed(kInfoStart, 2u));
    CHECK(check_code_valid({0, 0, 0xCA, 0xCA}) && !check_code_valid({0xCA, 0xCA, 0, 0}));
}

static int x_of(const TouchReport &r) {
    return r.x_low | r.x_high << 8;
}
static int y_of(const TouchReport &r) {
    return r.y_low | r.y_high << 8;
}

static void test_places() {
    /* What the user sees as the top left in landscape, and the panel's own corners when nobody turned the picture. */
    const auto at = [](Vector panel, uint32_t q) { return touch_report(0u, panel, q); };
    CHECK(x_of(at({749, 0}, 0u)) == 0 && y_of(at({749, 0}, 0u)) == 0);
    CHECK(x_of(at({0, 1333}, 0u)) == kLogicalMax && y_of(at({0, 1333}, 0u)) == kLogicalMax);
    CHECK(x_of(at({0, 0}, 1u)) == 0 && y_of(at({0, 0}, 1u)) == 0);
    CHECK(x_of(at({749, 1333}, 1u)) == kLogicalMax && y_of(at({749, 1333}, 1u)) == kLogicalMax);
    /* Every pixel in the range, and pixels next to each other tell apart. */
    for (uint32_t q = 0u; q < 4u; ++q)
        for (int y = 0; y < kPanelHeight; ++y) {
            const TouchReport a = at({300, y}, q);
            CHECK(x_of(a) <= kLogicalMax && y_of(a) <= kLogicalMax);
            CHECK(y == 0 || !(a == at({300, y - 1}, q)));
        }
}

/* The reports of a finger that moves along `path`, a place every 16 ms, and is then lifted for 0.2 s. */
struct Seen {
    std::vector<TouchReport> reports; /* only what changes */
    uint32_t presses = 0u, releases = 0u, seconds = 0u;
};
static void add(Seen &s, const TouchReport &r) {
    const uint8_t before = s.reports.empty() ? 0u : s.reports.back().bits;
    s.presses += (r.bits & ~before & kPressed) != 0u;
    s.releases += (~r.bits & before & kPressed) != 0u;
    s.seconds += (r.bits & ~before & kSecondary) != 0u;
    CHECK((r.bits & (kPressed | kSecondary)) != (kPressed | kSecondary));
    CHECK((r.bits & (kPressed | kSecondary)) == 0u || (r.bits & kInRange) != 0u);
    CHECK((before & (kPressed | kSecondary)) == 0u || (r.bits & kInRange) != 0u); /* up first, then gone */
    if (s.reports.empty() || !(s.reports.back() == r)) s.reports.push_back(r);
}
static Seen play(const std::vector<Vector> &path, uint32_t start_ms = 1000u) {
    Finger f(1u);
    Seen s;
    uint32_t now = start_ms;
    Touch t = {};
    for (const Vector v : path) {
        t = {true, 1u, v};
        for (int i = 0; i < 2; ++i, now += 8u)
            add(s, f.update(now, t));
    }
    t.down = false;
    for (int i = 0; i < 25; ++i, now += 8u)
        add(s, f.update(now, t));
    CHECK(!f.busy() && s.presses == s.releases && s.reports.back().bits == 0u);
    return s;
}

static void test_gestures() {
    { /* a tap with a finger that is not quite still: one click, where it was put down */
        const Seen s = play({{100, 200}, {103, 204}, {106, 205}});
        CHECK(s.presses == 1u && s.seconds == 0u);
        CHECK(s.reports[0] == touch_report(kInRange, {100, 200}, 1u)); /* the pointer is there first */
        CHECK(s.reports[1] == touch_report(kInRange | kPressed, {100, 200}, 1u));
        CHECK(s.reports[2] == touch_report(kInRange, {100, 200}, 1u));
        CHECK(s.reports.size() == 4u);
    }
    { /* a drag is pressed at its start and ends at its last place */
        std::vector<Vector> path;
        for (int i = 0; i <= 20; ++i)
            path.push_back({100, 200 + 10 * i});
        const Seen s = play(path);
        CHECK(s.presses == 1u && s.seconds == 0u);
        CHECK(s.reports[1] == touch_report(kInRange | kPressed, {100, 200}, 1u));
        CHECK(s.reports[s.reports.size() - 3u] == touch_report(kInRange | kPressed, {100, 400}, 1u));
        CHECK(s.reports[s.reports.size() - 2u] == touch_report(kInRange, {100, 400}, 1u));
    }
    { /* resting it is one secondary click, and moving on is no drag */
        std::vector<Vector> path(50, Vector{100, 200});
        path.push_back({300, 600});
        const Seen s = play(path);
        CHECK(s.presses == 0u && s.seconds == 1u);
    }
    CHECK(play(std::vector<Vector>(36, Vector{100, 200})).presses == 1u); /* 0.58 s */
    CHECK(play({{100, 200}}, 0xFFFFFFF0u).presses == 1u); /* the clock's end is within the tap */
    { /* the next finger, without a lift between: the first one clicks, then the second */
        Finger f(1u);
        Seen s;
        uint32_t now = 0u;
        for (const Touch t : {Touch{true, 1u, {100, 100}}, Touch{true, 2u, {500, 900}}, Touch{}})
            for (int i = 0; i < 20; ++i, now += 8u)
                add(s, f.update(now, t));
        CHECK(s.presses == 2u && s.releases == 2u);
        bool jumped = false; /* a press never travels from one finger to the other */
        for (size_t i = 1u; i < s.reports.size(); ++i)
            jumped |= (s.reports[i].bits & s.reports[i - 1u].bits & kPressed) != 0u;
        CHECK(!jumped);
    }
    { /* silence: up, without a click */
        Finger f(1u);
        (void)f.update(0u, {true, 1u, {100, 100}});
        CHECK(f.release(4u).bits == 0u && !f.busy());
        CHECK(f.update(8u, Touch{}).bits == 0u);
        (void)f.update(16u, {true, 1u, {100, 100}});
        CHECK(f.update(24u, {true, 1u, {200, 100}}).bits == (kInRange | kPressed));
        CHECK(f.release(32u).bits == kInRange && f.update(40u, Touch{}).bits == kInRange);
        CHECK(f.update(48u, Touch{}).bits == 0u && !f.busy());
    }
}

/* The clicks when a finger taps at `first`, is up for `gap_ms`, and lands at `second` for `ms`, moving `step` pixels every
 * 8 ms. */
static std::vector<TouchReport> clicks(Vector first, Vector second, uint32_t gap_ms, uint32_t ms = 64u,
                                       int step = 0) {
    Finger f(1u, true);
    Seen s;
    std::vector<TouchReport> out;
    for (uint32_t now = 0u; now < 64u + gap_ms + ms + 200u; now += 8u) {
        const uint32_t later = now - 64u - gap_ms;
        const Touch t = now < 64u ? Touch{true, 1u, first}
                        : later < ms
                            ? Touch{true, 1u, {second.x, second.y + step * static_cast<int>(later / 8u)}}
                            : Touch{};
        const uint32_t before = s.presses;
        const TouchReport r = f.update(now, t);
        add(s, r);
        if (s.presses != before) out.push_back(r);
    }
    CHECK(!f.busy() && s.presses == s.releases);
    return out;
}
static void test_double_taps() {
    const auto pressed = [](Vector at) { return touch_report(kInRange | kPressed, at, 1u); };
    /* Pairs of taps by the user that macOS took for single ones: up to 44 pixels apart. */
    for (const Vector d : {Vector{5, 0}, Vector{-26, 13}, Vector{-36, -25}, Vector{36, 15}}) {
        const auto c = clicks({300, 400}, {300 + d.x, 400 + d.y}, 104u);
        CHECK(c.size() == 2u && c[0] == pressed({300, 400}) && c[1] == c[0]);
    }
    const Vector near = {320, 410};
    auto c = clicks({300, 400}, {400, 400}, 104u); /* another place */
    CHECK(c.size() == 2u && c[1] == pressed({400, 400}));
    c = clicks({300, 400}, near, 600u); /* later */
    CHECK(c.size() == 2u && c[1] == pressed(near));
    for (const uint32_t ms : {32u, 304u}) { /* a flick and a drag begin where the finger landed */
        c = clicks({300, 400}, near, 104u, ms, 12);
        CHECK(c.size() == 2u && c[1] == pressed(near));
    }
    CHECK(clicks({300, 400}, near, 104u, 800u).size() == 1u); /* resting it is no second click */
    {                                                         /* a third tap belongs to the first place too */
        Finger f(1u, true);
        Seen s;
        for (uint32_t now = 0u; now < 700u; now += 8u) {
            const uint32_t tap = now / 200u;
            const TouchReport r =
                f.update(now, {tap < 3u && now % 200u < 64u, 1u, {300 + 25 * static_cast<int>(tap), 400}});
            add(s, r);
            if ((r.bits & kPressed) != 0u) CHECK(r == pressed({300, 400}));
        }
        CHECK(s.presses == 3u);
    }
}

/* A finger that may be the first of several does not press at once, but its way is never lost. */
static void test_patience() {
    for (const uint32_t steps : {4u, 5u, 30u}) { /* a flick that ends before kLandMs, and two that do not */
        Finger f(1u, true);
        Seen s;
        uint32_t now = 0u;
        int x = 100;
        for (uint32_t i = 0u; i < steps; ++i, now += 8u) {
            x = 100 + 20 * static_cast<int>(i);
            add(s, f.update(now, {true, 1u, {x, 200}}));
            if (now < Finger::kLandMs) CHECK(s.presses == 0u && f.may_yield());
        }
        for (int i = 0; i < 10; ++i, now += 8u)
            add(s, f.update(now, Touch{}));
        CHECK(!f.busy() && s.presses == 1u && s.releases == 1u);
        CHECK(s.reports[1] == touch_report(kInRange | kPressed, {100, 200}, 1u));
        CHECK(s.reports[s.reports.size() - 3u] == touch_report(kInRange | kPressed, {x, 200}, 1u));
        CHECK(s.reports[s.reports.size() - 2u] == touch_report(kInRange, {x, 200}, 1u));
    }
}

static void test_volume() {
    VolumeKeys v;
    CHECK(v.update(0xFFFFu) == 0u && v.update(0xFFFEu) == 0u && v.update(0xFFFEu) == kVolumeUp);
    CHECK(v.update(0xFFFDu) == kVolumeUp && v.update(0xFFFDu) == kVolumeDown);
    CHECK(v.update(0xFFFCu) == kVolumeDown && v.update(0xFFFCu) == (kVolumeUp | kVolumeDown));
    CHECK(v.update(0xFFFFu) != 0u && v.update(0xFFFFu) == 0u);
    CHECK(v.update(0u) == 0u && v.update(0u) == 0u);                   /* not a keypad */
    CHECK(v.update(0xFFFEu) == 0u && v.update(0xFFFFu) == 0u);         /* a glitch */
    CHECK(v.update(0x1FFFEu) == 0u && v.update(0xFFFEu) == kVolumeUp); /* the upper half does not count */
}

/* Bits of a report that a descriptor describes, and balanced collections. */
template <size_t N> static uint32_t report_bits(const uint8_t (&d)[N]) {
    uint32_t size = 0u, count = 0u, bits = 0u;
    int depth = 0;
    for (size_t i = 0u; i < N;) {
        const uint8_t item = d[i];
        const uint32_t bytes = (item & 3u) == 3u ? 4u : item & 3u;
        CHECK(i + bytes < N || bytes == 0u);
        uint32_t value = 0u;
        for (uint32_t b = 0u; b < bytes; ++b)
            value |= static_cast<uint32_t>(d[i + 1u + b]) << (8u * b);
        switch (item & 0xFCu) {
        case 0x74u:
            size = value;
            break;
        case 0x94u:
            count = value;
            break;
        case 0x80u:
            bits += size * count;
            break;
        case 0xA0u:
            ++depth;
            break;
        case 0xC0u:
            --depth;
            break;
        }
        i += 1u + bytes;
    }
    CHECK(depth == 0);
    return bits;
}

int main() {
    test_frames();
    test_several_fingers();
    test_patience();
    test_commands();
    test_places();
    test_gestures();
    test_double_taps();
    test_volume();
    CHECK(report_bits(kDigitizerDescriptor) == 8u * sizeof(TouchReport));
    CHECK(report_bits(kTabletDescriptor) == 8u * sizeof(TouchReport));
    CHECK(report_bits(kButtonsDescriptor) == 8u);
    return 0;
}
