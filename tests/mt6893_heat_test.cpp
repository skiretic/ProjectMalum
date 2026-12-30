// SPDX-License-Identifier: MIT
/* Host test of what macOS is told about the Retroid Pocket 4 Pro's heat. */
#include <cstdio>
#include <cstdlib>

#include "mt6893_heat_policy.hpp"

using namespace malum;
using namespace malum::mt6893_heat;

#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                             \
            std::exit(1);                                                                                    \
        }                                                                                                    \
    } while (0)

struct Run {
    Heat heat;
    mt6893_safety::Reading r{};
    explicit Run(uint32_t start_ms = 1000u) {
        r.now_ms = r.at_ms = start_ms;
        r.soc_ok = r.board_ok = true;
        r.soc_mc = 45000;
        r.board_mc = 35000;
        r.gpu_mc[0] = r.gpu_mc[1] = 45000;
    }
    Level seconds(uint32_t n, bool fresh = true) {
        for (; n; --n) {
            r.now_ms += 1000u;
            if (fresh) r.at_ms = r.now_ms;
            (void)heat.step(r);
            CHECK(static_cast<uint32_t>(heat.level()) < 4u);
        }
        return heat.level();
    }
};

int main() {
    Run a;
    CHECK(a.seconds(100) == Level::Nominal);
    a.r.soc_mc = 82000; /* a moment is no news */
    CHECK(a.seconds(4) == Level::Nominal);
    a.r.soc_mc = 79000;
    CHECK(a.seconds(1) == Level::Nominal);
    a.r.soc_mc = 82000;
    CHECK(a.seconds(4) == Level::Nominal);
    CHECK(a.seconds(3) == Level::Fair);
    a.r.soc_mc = 76000; /* not cool enough yet */
    CHECK(a.seconds(100) == Level::Fair);
    a.r.soc_mc = 74000;
    CHECK(a.seconds(10) == Level::Fair);
    CHECK(a.seconds(10) == Level::Nominal);

    Run gpu; /* the GPU alone, and a sensor that is silent */
    gpu.r.gpu_mc[0] = mt6893_safety::kNoReading;
    CHECK(gpu.seconds(20) == Level::Nominal);
    gpu.r.gpu_mc[1] = 86000;
    CHECK(gpu.seconds(10) == Level::Serious);
    gpu.r.gpu_mc[1] = 78000; /* down by one, not to nothing */
    CHECK(gpu.seconds(30) == Level::Fair);

    Run board;
    board.r.board_mc = 51000;
    CHECK(board.seconds(10) == Level::Fair);
    board.r.board_mc = 53500;
    CHECK(board.seconds(10) == Level::Serious);
    board.r.board_ok = false;
    CHECK(board.seconds(30) == Level::Nominal);

    Run silent; /* no reading, or an old one: never "nominal" */
    silent.r.soc_ok = false;
    CHECK(silent.seconds(10) == Level::Fair);
    Run old;
    CHECK(old.seconds(4, false) == Level::Nominal);
    CHECK(old.seconds(10, false) == Level::Fair);
    Run stopping;
    stopping.r.stopping = true;
    CHECK(stopping.seconds(10) == Level::Serious);

    Run wrap(~0u - 3000u); /* the milliseconds run over */
    wrap.r.soc_mc = 82000;
    CHECK(wrap.seconds(8) == Level::Fair);
    std::puts("mt6893_heat_test: ok");
}
