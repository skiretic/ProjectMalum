/* Host unit test of the hands-on input test's steps and large letters. With an argument, prints all banners. */
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "mt6893_guide_proto.hpp"

using namespace malum::mt6893_guide;

#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                             \
            std::exit(1);                                                                                    \
        }                                                                                                    \
    } while (0)

static Event wait(Guide &g, uint32_t &now, const Input &in, uint32_t most_ms) {
    for (const uint32_t end = now + most_ms; now < end;) {
        now += 20u;
        if (const Event e = g.tick(now, in); e != Event::None) return e;
    }
    return Event::None;
}

static void answer(const Step &s, Input &in) {
    constexpr int kX[4] = {0, 1, 0, -1}, kY[4] = {-1, 0, 1, 0};
    switch (s.kind) {
    case Kind::HandsOff:
        break;
    case Kind::Any:
    case Kind::Letter:
        ++in.keys, in.letter = s.want;
        break;
    case Kind::Button:
        ++in.presses, in.button = s.want, in.arrow = 0u;
        break;
    case Kind::Arrow:
        ++in.presses, in.button = 8u, in.arrow = kArrows[s.want];
        break;
    case Kind::Pointer:
        in.x += 130 * kX[s.want], in.y += 130 * kY[s.want];
        break;
    case Kind::Scroll:
        in.right += 5 * kX[s.want], in.up -= 5 * kY[s.want];
        break;
    }
}

int main(int argc, char **) {
    { /* everything right */
        Guide g;
        Input in = {};
        uint32_t now = 0u;
        for (const Step &s : kSteps) {
            CHECK(wait(g, now, in, 400u) == Event::Show && &g.step() == &s);
            CHECK(wait(g, now, in, 1000u) == Event::None);
            answer(s, in);
            CHECK(wait(g, now, in, limit_ms(s.kind) + 20u) == Event::Ok && &g.step() == &s);
        }
        CHECK(g.finished() && g.passed() == (1u << kStepCount) - 1u && g.wrong() == 0u);
        CHECK(wait(g, now, in, 1000u) == Event::None);
    }
    { /* nobody there: it ends in time for a run limit of 360 s, which starts before the 45 s wait */
        Guide g;
        uint32_t now = 0u;
        while (!g.finished())
            (void)wait(g, now, {}, 100000u);
        CHECK(now < 310000u && g.passed() == 1u); /* hands off is all that worked */
    }
    { /* each wrong answer is told, and the right one still counts */
        for (uint32_t skip = 0u; skip < kStepCount; ++skip) {
            const Step &target = kSteps[skip];
            for (const Step &other : kSteps) {
                if (target.kind == Kind::Any || other.kind <= Kind::Any || &other == &target) continue;
                Guide g;
                Input in = {};
                uint32_t now = 0u;
                for (uint32_t i = 0u; i < skip; ++i) {
                    (void)wait(g, now, in, 1000u);
                    answer(kSteps[i], in);
                    CHECK(wait(g, now, in, 11000u) == Event::Ok);
                }
                CHECK(wait(g, now, in, 1000u) == Event::Show);
                answer(other, in);
                CHECK(wait(g, now, in, 100u) == Event::Wrong && &g.step() == &target);
                answer(target, in);
                CHECK(wait(g, now, in, 11000u) ==
                      (target.kind == Kind::HandsOff ? Event::Missed : Event::Ok));
                CHECK((g.wrong() >> skip & 1u) == 1u);
            }
        }
    }
    { /* a stick that keeps moving is told twice a step */
        Guide g;
        Input in = {};
        uint32_t told = 0u;
        for (uint32_t now = 0u; !g.finished(); now += 20u) {
            in.x += now % 6000u < 3000u ? 20 : -20;
            told += g.tick(now, in) == Event::Wrong;
        }
        CHECK(told <= 2u * kStepCount && told > kStepCount);
    }
    { /* a control that is still held does not answer the next question; one that is stuck does not stop the test */
        Guide g;
        Input in = {};
        in.held = 1u;
        uint32_t now = 0u;
        CHECK(wait(g, now, in, 100u) == Event::Show && wait(g, now, in, 11000u) == Event::Ok);
        CHECK(wait(g, now, in, 2900u) == Event::None && wait(g, now, in, 200u) == Event::Show);
    }
    CHECK(way(99, 0, 100) == kNoWay && way(100, 51, 100) == kNoWay && way(-100, 50, 100) == kLeft);
    CHECK(way(3, -120, 100) == kUp && way(0, 120, 100) == kDown);

    char row[kBannerColumns + 1u];
    size_t bytes = 0u;
    for (const Step &s : kSteps)
        for (uint32_t i = 0u; i < kBannerRows; ++i) {
            CHECK(banner_row(s.label, i, row));
            CHECK(std::strlen(row) <= kBannerColumns);
            bytes += std::strlen(row) + 1u;
            if (argc > 1) std::printf("%s\n%s", row, i + 1u == kBannerRows ? "\n" : "");
        }
    CHECK(bytes < 12000u); /* the RAM console keeps the last 16 KB */
    CHECK(banner_row("A B", 0u, row) && std::strcmp(row, " ###     ####") == 0);
    CHECK(!banner_row("ABCDEFGHIJKLMNOP", 0u, row));
    if (argc > 1) std::printf("%zu bytes\n", bytes);
    return 0;
}
