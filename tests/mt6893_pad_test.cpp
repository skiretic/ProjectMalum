// SPDX-License-Identifier: MIT
/* Host unit test of the Retroid Pocket 4 Pro's gamepad: frames with lost and damaged bytes, the mapping, and the
 * directions for every orientation of the picture. Frames are written out by hand or built here, apart from the code. */
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "mt6893_pad_proto.hpp"

using namespace malum::mt6893_pad;
using Bytes = std::vector<uint8_t>;

#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                             \
            std::exit(1);                                                                                    \
        }                                                                                                    \
    } while (0)

static const Report kRest = {0u, 1786, 1808, -57, 42, 9, 4};

static Bytes frame(uint8_t sequence, uint8_t command, const Bytes &payload) {
    Bytes f = {0xA5,
               0xD3,
               0x5A,
               0x3D,
               sequence,
               command,
               static_cast<uint8_t>(payload.size()),
               static_cast<uint8_t>(payload.size() >> 8)};
    f.insert(f.end(), payload.begin(), payload.end());
    uint8_t sum = 0;
    for (size_t i = 4; i < f.size(); ++i)
        sum ^= f[i];
    f.push_back(sum);
    return f;
}

static Bytes input(uint8_t sequence, const Report &r) {
    Bytes p = {static_cast<uint8_t>(r.buttons >> 8), static_cast<uint8_t>(r.buttons)};
    for (const int32_t v : {r.l2, r.r2, r.left_x, r.left_y, r.right_x, r.right_y}) {
        p.push_back(static_cast<uint8_t>(v));
        p.push_back(static_cast<uint8_t>(static_cast<uint32_t>(v) >> 8));
    }
    return frame(sequence, 2, p);
}

static std::vector<Frame> parse(FrameParser &parser, const Bytes &bytes) {
    std::vector<Frame> out;
    Frame f;
    for (const uint8_t b : bytes) {
        parser.push(b);
        while (parser.next(f))
            out.push_back(f);
    }
    return out;
}

static Bytes operator+(Bytes a, const Bytes &b) {
    a.insert(a.end(), b.begin(), b.end());
    return a;
}

static void test_frames() {
    /* Sequence 0x41, all at rest: 0x41 ^ 0x02 ^ 0x0E ^ the payload's bytes = 0x5E. */
    const Bytes known = {0xA5, 0xD3, 0x5A, 0x3D, 0x41, 0x02, 0x0E, 0x00, 0x00, 0x00, 0xFA, 0x06,
                         0x10, 0x07, 0xC7, 0xFF, 0x2A, 0x00, 0x09, 0x00, 0x04, 0x00, 0xB9};
    CHECK(input(0x41, kRest) == known);
    FrameParser parser;
    auto got = parse(parser, known);
    CHECK(got.size() == 1u && got[0].sequence == 0x41 && got[0].command == 2 && got[0].length == 14u);
    Report r = {};
    CHECK(decode_report(got[0], r));
    CHECK(r.buttons == 0u && r.l2 == 1786 && r.r2 == 1808 && r.left_x == -57 && r.left_y == 42 &&
          r.right_x == 9 && r.right_y == 4);

    uint8_t out[32];
    CHECK(build_command(7u, kSetUpReports, sizeof(kSetUpReports), out, sizeof(out)) == 19u);
    CHECK(Bytes(out, out + 19) == frame(7u, 1u, {5, 1, 0, 0, 0, 5, 0, 0, 0, 4}));
    CHECK(out[18] == (7 ^ 1 ^ 10 ^ 5 ^ 1 ^ 5 ^ 4));
    CHECK(build_command(7u, kSetUpReports, sizeof(kSetUpReports), out, 18u) == 0u);
    CHECK(build_command(7u, kScreenOn, kMaxPayload + 1u, out, sizeof(out)) == 0u);

    /* Garbage in front, control frames, the longest payload, an empty one. */
    FrameParser mixed;
    got = parse(mixed, Bytes{0, 0xA5, 0xA5, 0xD3, 9} + known + frame(1, 1, {1}) +
                           frame(2, 1, Bytes(kMaxPayload, 0x55)) + frame(3, 9, {}) + known);
    CHECK(got.size() == 5u && got[1].payload[0] == 1 && got[2].length == kMaxPayload && got[3].length == 0u);
    CHECK(mixed.stats().skipped == 5u && mixed.stats().bad_checksum == 0u);
}

static void test_bounds() {
    /* A length that cannot be: found at once, without waiting for that many bytes. */
    for (const uint32_t length : {kMaxPayload + 1u, 299u, 0xFFFFu}) {
        FrameParser parser;
        const Bytes bad = {
            0xA5, 0xD3, 0x5A, 0x3D, 1, 2, static_cast<uint8_t>(length), static_cast<uint8_t>(length >> 8)};
        CHECK(parse(parser, bad + input(2, kRest)).size() == 1u && parser.stats().bad_length == 1u);
    }
    /* Input reports of another size, and values that no control produces. */
    FrameParser parser;
    Report r;
    for (const auto &f :
         parse(parser, frame(1, 2, Bytes(13, 0)) + frame(1, 2, Bytes(15, 0)) + frame(1, 1, Bytes(14, 0))))
        CHECK(!decode_report(f, r));
    for (int i = 0; i < 6; ++i)
        for (const int32_t wild : {-32768, 32767, i < 2 ? -1 : -1601, i < 2 ? 2201 : 1601}) {
            Report w = kRest;
            (&w.l2)[i] = wild;
            const auto got = parse(parser, input(1, w));
            CHECK(got.size() == 1u && !decode_report(got[0], r));
        }
    /* push() without next() must stay inside the buffer. */
    FrameParser lazy;
    for (int i = 0; i < 1000; ++i)
        lazy.push(0xA5);
    lazy.reset();
    CHECK(parse(lazy, input(1, kRest)).size() == 1u);
}

/* Lose every possible run of bytes from the middle one of three frames. Only reports that were
 * sent may come out, and the third must arrive. With each sequence number, so that every checksum occurs: a plain XOR check accepts some. */
static void test_losses() {
    uint32_t plain_xor_accepts = 0;
    for (int sequence = 0; sequence < 256; ++sequence) {
        Report a = kRest, b = kRest, c = kRest;
        a.left_x = 500, b.left_x = 600, c.left_x = 700;
        const Bytes first = input(static_cast<uint8_t>(sequence), a),
                    second = input(static_cast<uint8_t>(sequence + 1), b),
                    third = input(static_cast<uint8_t>(sequence + 2), c);
        for (size_t at = 0; at < second.size(); ++at)
            for (size_t count = 1; at + count <= second.size(); ++count) {
                Bytes cut = second;
                cut.erase(cut.begin() + static_cast<long>(at), cut.begin() + static_cast<long>(at + count));
                const Bytes joined = cut + third;
                if (at >= 8) {
                    uint8_t sum = 0;
                    for (size_t i = 4; i < 23; ++i)
                        sum ^= joined[i];
                    plain_xor_accepts += sum == 0;
                }
                FrameParser parser;
                bool saw_third = false;
                /* a fourth frame, since the third one's end may have to wait for it */
                for (const Frame &f : parse(parser, first + joined + first)) {
                    const Bytes same(f.payload, f.payload + f.length);
                    const auto is = [&](const Bytes &whole) {
                        return same == Bytes(whole.begin() + 8, whole.end() - 1);
                    };
                    Report r;
                    if (!decode_report(
                            f, r)) { /* a loss in the header can make a short frame, which does nothing */
                        CHECK(f.command != kCommandControl);
                        continue;
                    }
                    CHECK(is(first) || is(second) || is(third));
                    saw_third |= is(third);
                }
                CHECK(saw_third);
            }
    }
    CHECK(plain_xor_accepts > 0u); /* the test does reach the case */
}

/* The driver starts in the middle of a frame: that one is skipped and counted, nothing else. On the device it was 18 bytes. */
static void test_late_start() {
    const Bytes one = input(1u, {}), two = input(2u, {});
    for (size_t at = 1u; at < one.size(); ++at) {
        FrameParser parser;
        CHECK(parse(parser, Bytes(one.begin() + static_cast<long>(at), one.end()) + two).size() == 1u);
        const ParserStats &s = parser.stats();
        CHECK(s.skipped == one.size() - at && s.bad_checksum + s.bad_length + s.spliced == 0u);
    }
}

static void test_noise() {
    uint32_t seed = 12345u;
    const auto random = [&] { return (seed = seed * 1103515245u + 12345u) >> 16; };
    FrameParser parser;
    Frame f;
    for (int i = 0; i < 2000000; ++i) {
        /* bytes of the magic often, so that the resynchronisation has work */
        parser.push(random() % 3u == 0u ? kMagic[random() % 4u] : static_cast<uint8_t>(random()));
        while (parser.next(f))
            CHECK(f.length <= kMaxPayload);
    }
    /* At most one following frame is lost. */
    CHECK(parse(parser, Bytes(kMaxPayload + 9u, 0u)).size() <= 1u);
    CHECK(parse(parser, input(1, kRest)).size() == 1u);
    /* Damaged bytes: the frame is dropped, the next one arrives. */
    for (size_t at = 0; at < 23u; ++at)
        for (int bit = 0; bit < 8; ++bit) {
            FrameParser one;
            Bytes bad = input(1, kRest);
            bad[at] ^= static_cast<uint8_t>(1 << bit);
            Report r;
            uint32_t reports = 0;
            for (const Frame &g :
                 parse(one, bad + input(2, kRest) + input(3, kRest) + input(4, kRest) + input(5, kRest))) {
                CHECK(g.sequence != 1u);
                reports += decode_report(g, r);
            }
            CHECK(reports >= 3u);
        }
}

static KeyboardReport keys_for(uint16_t buttons, uint32_t quarters = 0u) {
    Mapper m(quarters);
    Report r = kRest;
    r.buttons = buttons;
    m.update(r, 8000u);
    CHECK(m.keyboard().keys[0] == 0u && m.keyboard().modifiers == 0u &&
          m.mouse().buttons == 0u); /* one is not enough */
    m.update(r, 8000u);
    return m.keyboard();
}

static uint8_t click_for(Report r) {
    Mapper m;
    m.update(r, 8000u);
    m.update(r, 8000u);
    CHECK(m.keyboard().keys[0] == 0u);
    return m.mouse().buttons;
}

static void test_buttons() {
    CHECK(keys_for(1u << 14).keys[0] == 0x28u); /* A: Return */
    CHECK(keys_for(1u << 15).keys[0] == 0x29u); /* B: Escape */
    CHECK(keys_for(1u << 12).keys[0] == 0x2Cu); /* X: Space */
    CHECK(keys_for(1u << 13).keys[0] == 0x2Bu); /* Y: Tab */
    CHECK(keys_for(1u << 2).modifiers == 0x02u && keys_for(1u << 3).modifiers == 0x08u);
    for (const int unused : {4, 5, 6, 7}) {
        const KeyboardReport k = keys_for(static_cast<uint16_t>(1u << unused));
        CHECK(k.keys[0] == 0u && k.modifiers == 0u);
    }
    const KeyboardReport all = keys_for(0xFFFFu);
    CHECK(all.modifiers == 0x0Au && all.keys[kKeySlots - 1u] != 0u);

    Report r = kRest;
    r.buttons = 1u << 1; /* R1 */
    CHECK(click_for(r) == 1u);
    r.buttons = 1u << 0; /* L1 */
    CHECK(click_for(r) == 2u);
    r = kRest, r.r2 = 376;
    CHECK(click_for(r) == 1u);
    r = kRest, r.l2 = 538;
    CHECK(click_for(r) == 2u);
    CHECK(click_for(kRest) == 0u);

    /* A trigger held near one threshold does not flicker. */
    Mapper m;
    uint32_t changes = 0, last = 0;
    for (const int32_t level :
         {1786, 1300, 1160, 1140, 1140, 1160, 1140, 1390, 1200, 1390, 1410, 1410, 1390, 1160}) {
        Report t = kRest;
        t.r2 = level;
        m.update(t, 8000u);
        changes += m.mouse().buttons != last;
        last = m.mouse().buttons;
    }
    CHECK(changes == 2u && last == 0u);

    /* One wrong report between good ones neither presses nor releases anything. */
    Mapper held;
    Report a = kRest, wrong = kRest;
    a.buttons = 1u << 14;
    wrong.buttons = 0x2413u, wrong.r2 = 100;
    for (const Report &x : {a, a, wrong, a, a})
        held.update(x, 8000u);
    CHECK(held.held() == 1u << 14);
    Mapper idle;
    for (const Report &x : {kRest, wrong, kRest, kRest}) {
        idle.update(x, 8000u);
        CHECK(idle.held() == 0u);
    }
    held.release();
    CHECK(held.held() == 0u && held.keyboard().keys[0] == 0u);
}

struct Moved {
    int x = 0, y = 0, wheel = 0, pan = 0;
};
static Moved hold(const Report &r, uint32_t quarters, uint32_t reports = 125u, uint32_t us = 8000u) {
    Mapper m(quarters);
    Moved sum;
    for (uint32_t i = 0; i < reports; ++i) {
        m.update(r, us);
        sum.x += m.mouse().x, sum.y += m.mouse().y, sum.wheel += m.mouse().wheel, sum.pan += m.mouse().pan;
    }
    return sum;
}

/* What the user pushes, in landscape with A/B/X/Y on the right. The sticks count up to the left and upwards. */
static const struct {
    const char *name;
    int32_t raw_x, raw_y;
    int button;
} kPushed[4] = {{"up", 0, 1276, 8}, {"right", -1184, 0, 11}, {"down", 0, -1272, 9}, {"left", 1323, 0, 10}};
/* What that is in the picture, x to the right and y down, and the arrow key. */
struct Seen {
    int x, y, key;
};
constexpr Seen kSeenUp = {0, -1, 0x52}, kSeenRight = {1, 0, 0x4F}, kSeenDown = {0, 1, 0x51},
               kSeenLeft = {-1, 0, 0x50};
static const struct {
    int degrees;
    Seen seen[4]; /* for up, right, down, left */
} kOrientations[] = {
    /* The picture is upright in landscape, turned by our driver or by macOS. */
    {0, {kSeenUp, kSeenRight, kSeenDown, kSeenLeft}},
    /* The panel's own portrait picture, its bottom at A/B/X/Y: pushing right is down in it, up is right. */
    {90, {kSeenRight, kSeenDown, kSeenLeft, kSeenUp}},
    {180, {kSeenDown, kSeenLeft, kSeenUp, kSeenRight}},
    {270, {kSeenLeft, kSeenUp, kSeenRight, kSeenDown}},
};

static void test_directions() {
    const auto sign = [](int v) { return (v > 0) - (v < 0); };
    for (const auto &o : kOrientations) {
        uint32_t quarters = 9u;
        CHECK(quarter_turns(o.degrees, quarters));
        for (int d = 0; d < 4; ++d) {
            const Seen &want = o.seen[d];
            Report r = kRest;
            r.left_x = kPushed[d].raw_x, r.left_y = kPushed[d].raw_y;
            Moved m = hold(r, quarters);
            CHECK(sign(m.x) == want.x && sign(m.y) == want.y && m.wheel == 0 && m.pan == 0);
            r = kRest;
            r.right_x = kPushed[d].raw_x, r.right_y = kPushed[d].raw_y;
            m = hold(r, quarters);
            CHECK(m.x == 0 && m.y == 0 && sign(m.pan) == want.x && sign(-m.wheel) == want.y);
            CHECK(keys_for(static_cast<uint16_t>(1u << kPushed[d].button), quarters).keys[0] == want.key);
        }
    }
    CHECK(Mapper().keyboard().keys[0] == 0u);
    Mapper standard; /* landscape without any setting */
    Report up = kRest;
    up.left_x = 0, up.left_y = 1276;
    for (int i = 0; i < 10; ++i)
        standard.update(up, 8000u);
    CHECK(standard.mouse().y < 0 && standard.mouse().x == 0);
    uint32_t q = 0u;
    for (const int bad : {-90, 1, 45, 360, 450})
        CHECK(!quarter_turns(bad, q));
}

/* The panel's corners as the user sees them in landscape: its first pixel is at the bottom left, its x runs upwards and
 * its y to the right. */
static void test_places() {
    const auto is = [](Vector v, int x, int y) { return v.x == x && v.y == y; };
    const Vector top_left = {749, 0}, top_right = {749, 1333}, bottom_right = {0, 1333}, bottom_left = {0, 0};
    CHECK(is(place(top_left, 0u), 0, 0) && is(place(top_right, 0u), 1333, 0));
    CHECK(is(place(bottom_right, 0u), 1333, 749) && is(place(bottom_left, 0u), 0, 749));
    CHECK(is(place({734, 56}, 0u), 56, 15)); /* measured under Linux at the top left */
    for (const Vector v : {top_left, top_right, bottom_right, bottom_left, Vector{3, 1000}}) {
        CHECK(is(place(v, 1u), v.x, v.y)); /* the panel's own picture */
        CHECK(is(place(v, 3u), 749 - v.x, 1333 - v.y));
        CHECK(is(place(v, 2u), 1333 - v.y, v.x));
    }
    /* A finger that moves and a stick that is pushed the same way agree. */
    for (uint32_t q = 0u; q < 4u; ++q) {
        const Vector a = place({400, 600}, q), up = place({410, 600}, q), right = place({400, 610}, q);
        CHECK(is(turn(Vector{0, -10}, q), up.x - a.x, up.y - a.y));
        CHECK(is(turn(Vector{10, 0}, q), right.x - a.x, right.y - a.y));
    }
}

static void test_motion() {
    /* Rest positions seen on the device, and the edge of the dead zone. */
    for (const int32_t x : {-91, -57, 0, 80, 160}) {
        Report r = kRest;
        r.left_x = x, r.left_y = 0;
        const Moved m = hold(r, 0u, 1000u);
        CHECK(m.x == 0 && m.y == 0);
    }
    Report r = kRest;
    r.left_x = -1300, r.left_y = 0;
    CHECK(hold(r, 0u).x == 899 || hold(r, 0u).x == 900); /* the edge, one second */
    /* The same way whatever the rate of the reports. */
    const int slow = hold(r, 0u, 50u, 20000u).x;
    CHECK(slow == hold(r, 0u).x);
    /* More push is never slower, and starts gently. */
    int last = 0;
    for (int32_t push = 0; push <= 1300; push += 10) {
        r.left_x = -push;
        const int x = hold(r, 0u).x;
        CHECK(x >= last);
        if (push == 280) CHECK(x > 0 && x < 60);
        last = x;
    }
    /* A diagonal is as fast as a straight line. */
    r.left_x = -920, r.left_y = -920;
    const Moved d = hold(r, 0u);
    CHECK(d.x == d.y && d.x > 620 && d.x < 640);
    /* A long pause does not make it jump. */
    r.left_x = -1300, r.left_y = 0;
    CHECK(hold(r, 0u, 1u, 0xFFFFFFFFu).x <= 45);
    r = kRest, r.right_y = 1300;
    CHECK(hold(r, 0u).wheel == 24 || hold(r, 0u).wheel == 25);
    CHECK(square_root(0u) == 0u && square_root(15u) == 3u && square_root(16u) == 4u &&
          square_root(5120000u) == 2262u);
}

/* The size of a report by its descriptor, and its application usage. */
template <size_t N> static void check_descriptor(const uint8_t (&d)[N], size_t bytes, uint32_t usage) {
    uint32_t size = 0, count = 0, bits = 0;
    int depth = 0;
    CHECK(d[2] == 0x09 && d[3] == usage);
    for (size_t i = 0; i < N;) {
        const uint32_t item = d[i] & 0xFCu, length = (d[i] & 3u) == 3u ? 4u : d[i] & 3u;
        CHECK(i + 1u + length <= N);
        const uint32_t value = length == 0u ? 0u : d[i + 1u];
        if (item == 0x74u) size = value;
        if (item == 0x94u) count = value;
        if (item == 0x80u) bits += size * count;
        depth += item == 0xA0u ? 1 : item == 0xC0u ? -1 : 0;
        i += 1u + length;
    }
    CHECK(depth == 0 && bits == 8u * bytes);
}

int main(int argc, char **argv) {
    if (argc == 2) { /* a raw capture of the UART */
        FrameParser parser;
        Bytes all;
        std::FILE *f = std::fopen(argv[1], "rb");
        CHECK(f);
        for (int c; (c = std::fgetc(f)) != EOF;)
            all.push_back(static_cast<uint8_t>(c));
        std::fclose(f);
        uint32_t reports = 0, refused = 0;
        Report r;
        for (const Frame &g : parse(parser, all))
            if (g.command == kCommandInput) decode_report(g, r) ? ++reports : ++refused;
        const ParserStats &s = parser.stats();
        std::printf("%zu bytes: %u frames, %u reports, %u refused, %u spliced, %u bad sums, %u bad lengths, "
                    "%u skipped\n",
                    all.size(), s.frames, reports, refused, s.spliced, s.bad_checksum, s.bad_length,
                    s.skipped);
        return 0;
    }
    CHECK(kClocksPerBit == 225u && __builtin_popcount(kExtraClocks) == 7);
    test_frames();
    test_bounds();
    test_losses();
    test_late_start();
    test_noise();
    test_buttons();
    test_directions();
    test_places();
    test_motion();
    check_descriptor(kMouseDescriptor, sizeof(MouseReport), 2u);
    check_descriptor(kKeyboardDescriptor, sizeof(KeyboardReport), 6u);
    return 0;
}
