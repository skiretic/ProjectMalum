// SPDX-License-Identifier: MIT
/* When the desktop counts as standing still, and above all when not. Then the driver around it, on a model of the kernel. */
#undef NDEBUG
#include <array>
#include <cassert>
#include <csetjmp>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>

#include "mt6893_unfreeze.cpp"

using namespace malum;
using namespace malum::mt6893_unfreeze;

namespace {
/* A desktop that somebody uses, a second at a time. */
struct Desktop {
    Policy policy;
    Sample s;
    uint32_t seconds = 0u;
    Desktop() {
        s.now_ms = 1000u;
        s.on = s.client = s.pointer = true;
        s.clients = 1u;
    }
    /* Until something is done, at most so long. */
    Answer run(uint32_t limit, const std::function<void(Sample &, uint32_t)> &each) {
        for (uint32_t i = 0u; i < limit; ++i) {
            s.now_ms += kStepMs + i % 7u;
            s.frames += 60u;
            each(s, i);
            const Answer a = policy.step(s);
            seconds = i + 1u;
            if (a.step != Step::Nothing) return a;
        }
        return {};
    }
};
constexpr uint32_t kDay = 86400u;

bool is(Answer a, Step step, Why why) {
    return a.step == step && a.why == why;
}

void quiet() {
    const auto nothing = [](Sample &, uint32_t) {};
    const auto never = [](uint32_t limit, const std::function<void(Sample &, uint32_t)> &each) {
        Desktop d;
        const Answer a = d.run(limit, each);
        assert(a.step == Step::Nothing);
    };
    never(kDay, nothing);                   /* a still picture for a day, also at the login window */
    never(kDay, [](Sample &s, uint32_t i) { /* a clock once a minute */
                                            if (i % 60u == 0u) ++s.swaps, ++s.pictures;
    });
    /* The display is off: nothing goes on, whatever is touched. Its frames may stop. */
    never(kDay, [](Sample &s, uint32_t) {
        s.on = false;
        ++s.moves;
        s.frames = 5u;
        s.waiting = true;
    });
    /* It goes off and on again: old times do not count on. */
    never(kDay, [](Sample &s, uint32_t i) {
        s.on = i % 15u != 0u;
        s.waiting = true;
    });
    /* Sleep: the time jumps. Between two of them there is less than any limit. */
    never(kDay, [](Sample &s, uint32_t i) {
        if (i % 14u == 0u) s.now_ms += 3600000u;
        s.waiting = true;
        s.frames = 7u;
        ++s.moves;
    });
    /* Before anybody has opened the display: no WindowServer in the restore environment. */
    never(kDay, [](Sample &s, uint32_t) { s.client = false; });
    /* Moves, each answered a second later. */
    never(kDay, [](Sample &s, uint32_t i) { i % 2u ? ++s.moves : ++s.swaps; });
    /* A pointer that nobody sees, as in a game or after typing: its moves need no swap. */
    never(kDay, [](Sample &s, uint32_t) {
        s.pointer = false;
        ++s.moves;
    });
    /* Somebody bumps into it a few times and goes away. */
    never(kDay, [](Sample &s, uint32_t i) { s.moves += i < kMoves - 1u; });
    /* Heavy load: a picture takes 60 s, and the pointer is answered as late. */
    never(kDay, [](Sample &s, uint32_t i) {
        s.busy = 97u;
        s.waiting = true;
        ++s.moves;
        if (i % 60u == 59u) ++s.pictures, ++s.swaps;
    });
    /* Slow but alive, without much load. */
    never(kDay, [](Sample &s, uint32_t i) {
        s.waiting = true;
        ++s.moves;
        if (i % 15u == 14u) ++s.pictures, ++s.swaps;
    });
    /* Log out and in: WindowServer goes for up to a minute, every ten minutes. */
    never(kDay, [](Sample &s, uint32_t i) {
        s.client = i % 600u > 60u;
        s.clients = 1u + i / 600u;
        s.swaps = i;
    });
    /* A shutdown that takes long: everything ends, and that is right. */
    never(kDay, [](Sample &s, uint32_t i) {
        s.stopping = i > 10u;
        if (i <= 10u) return;
        s.client = false;
        s.frames = 1u;
    });
}

void faults() {
    const auto stuck = [](Sample &s, uint32_t) { s.waiting = true; };
    {
        Desktop d;
        assert(is(d.run(100u, stuck), Step::EndWindowServer, Why::Picture) && d.seconds >= 20u &&
               d.seconds <= 22u);
        /* The new one shows its desktop. */
        assert(is(d.run(100u,
                        [](Sample &s, uint32_t i) {
                            s.client = i > 5u;
                            s.waiting = false;
                            if (i > 5u) s.clients = 2u;
                            if (i > 12u) ++s.swaps, ++s.pictures;
                        }),
                  Step::Recovered, Why::None));
        assert(d.seconds == 14u && !d.policy.good());
        /* The same again after five minutes: that did not help. */
        assert(d.run(300u, [](Sample &s, uint32_t) { s.waiting = false; }).step == Step::Nothing);
        assert(is(d.run(100u, stuck), Step::RestartMac, Why::Picture));
        assert(d.run(kDay, stuck).step == Step::Nothing); /* only once */
    }
    { /* long after, it counts as new; and a quarter of an hour without a fault is good */
        Desktop d;
        const auto fine = [](Sample &s, uint32_t) {
            s.waiting = false;
            s.clients = 2u;
            ++s.swaps;
        };
        assert(d.run(890u, fine).step == Step::Nothing && !d.policy.good());
        assert(d.run(15u, fine).step == Step::Nothing && d.policy.good());
        assert(is(d.run(100u, stuck), Step::EndWindowServer, Why::Picture) && !d.policy.good());
        assert(is(d.run(100u,
                        [](Sample &s, uint32_t) {
                            s.waiting = false;
                            s.clients = 3u;
                            ++s.swaps;
                        }),
                  Step::Recovered, Why::None));
        assert(d.run(700u, fine).step == Step::Nothing);
        assert(is(d.run(100u, stuck), Step::EndWindowServer, Why::Picture));
    }
    { /* It does not come back, or comes back without a picture. */
        for (const bool comes : {false, true}) {
            Desktop d;
            assert(is(d.run(100u, stuck), Step::EndWindowServer, Why::Picture));
            assert(is(d.run(200u,
                            [&](Sample &s, uint32_t i) {
                                s.client = comes && i > 3u;
                                if (s.client) s.clients = 2u;
                            }),
                      Step::RestartMac, Why::NoReturn));
            assert(d.seconds >= 119u && d.seconds <= 121u);
        }
    }
    { /* The old one cannot die: its client stays open, and swaps still come from it. */
        Desktop d;
        assert(is(d.run(100u, stuck), Step::EndWindowServer, Why::Picture));
        assert(is(d.run(200u, [](Sample &s, uint32_t) { ++s.swaps; }), Step::RestartMac, Why::NoReturn));
    }
    { /* Somebody tries for 20 s to move the pointer. */
        Desktop d;
        assert(is(d.run(100u, [](Sample &s, uint32_t i) { s.moves += i % 3u == 0u; }), Step::EndWindowServer,
                  Why::Pointer));
        assert(d.seconds >= 20u && d.seconds <= 24u);
    }
    { /* Under full load all of it takes four times as long. */
        Desktop d;
        assert(is(d.run(200u,
                        [&](Sample &s, uint32_t) {
                            s.busy = 95u;
                            stuck(s, 0u);
                        }),
                  Step::EndWindowServer, Why::Picture));
        assert(d.seconds >= 79u && d.seconds <= 82u);
    }
    {
        Desktop d;
        assert(is(d.run(100u, [](Sample &s, uint32_t) { s.frames = 9u; }), Step::RestartMac, Why::Frames) &&
               d.seconds <= 17u);
    }
    {
        Desktop d;
        assert(d.run(9u, [](Sample &, uint32_t) {}).step == Step::Nothing);
        assert(is(d.run(300u, [](Sample &s, uint32_t) { s.client = false; }), Step::RestartMac, Why::Gone));
        assert(d.seconds >= 119u && d.seconds <= 121u);
    }
}

void moves() {
    Moves m;
    assert(!m.to(100, 100) && !m.to(100, 100) && !m.to(700, 100) && m.to(755, 100) && !m.to(760, 90) &&
           m.to(760, 32000));
    uint32_t n = 0u;
    for (int i = 0; i < 100000; ++i) /* against an edge, and with a trembling stick */
        n += m.by(3, i % 2 ? 5 : -5);
    assert(n == 0u);
    for (int i = 0; i < 13; ++i)
        n += m.by(-3, 0);
    assert(n == 0u && m.by(-3, 0)); /* 42 back */
    for (int i = 0; i < 100; ++i)
        n += m.by(-3, 0);
    assert(n == 0u);
    for (int i = 0; i < 100; ++i) /* round and round */
        n += m.by(i % 20 < 10 ? 10 : -10, i % 20 < 10 ? -10 : 10);
    assert(n >= 9u && n <= 11u);
}

/* ---- the kernel, for the driver */
jmp_buf g_stop; /* watch() does not return */
alignas(16384) uint8_t g_memory[CR_SIZE];
struct Kernel {
    std::string log, name = "WindowServer";
    int mode = 2, sim = 0, pid = 300, killed = 0, reboots = 0, end_runs = 0;
    uint64_t now_us = 5000000u, end_us = 0u;
    bool display = true, waiting = false, page = true, dies = true;
    uint64_t pictures = 0u;
    std::function<void()> second = [] {};
} k;
} // namespace

namespace malum::mt6893_display {
Life life() noexcept {
    return {k.now_us / 16642u, k.pictures, true, k.waiting, true};
}
bool running() noexcept {
    return k.display;
}
} // namespace malum::mt6893_display
namespace malum::mt6893_safety {
void end_run(uint32_t) noexcept {
    ++k.end_runs;
}
} // namespace malum::mt6893_safety

extern "C" {
uintptr_t kpi_ml_io_map(uint64_t at, uint64_t) {
    return at == CR_PA && k.page ? reinterpret_cast<uintptr_t>(g_memory) : 0u;
}
int kpi_PE_parse_boot_argn(const char *name, void *to, int) {
    const int v = !std::strcmp(name, "malum_unfreeze") ? k.mode : k.sim;
    std::memcpy(to, &v, 4u);
    return v != 0;
}
void kpi_IOSleep(unsigned int ms) {
    k.now_us += ms * 1000u;
    if (k.now_us >= k.end_us) longjmp(g_stop, 1);
    k.second();
}
void kpi_absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns) {
    *ns = t * 1000u;
}
void kpi_clock_get_uptime(uint64_t *t) {
    *t = k.now_us;
}
void *kpi_IOCreateThread(void (*f)(void *), void *) {
    if (f == restart_thread) return f(nullptr), &k;
    if (!setjmp(g_stop)) f(nullptr);
    return &k;
}
int kpi_ml_get_cpu_count() {
    return 8;
}
void *kpi_cpu_to_processor(int) {
    return &k;
}
int kpi_processor_info(void *, int, void *, int *ticks, uint32_t *) {
    ticks[0] = static_cast<int>(k.now_us / 40000u);
    ticks[2] = static_cast<int>(k.now_us / 20000u);
    return 0;
}
void *kpi_current_proc() {
    return &k;
}
int kpi_proc_pid(void *) {
    return k.pid;
}
void kpi_proc_name(int, char *to, int n) {
    std::strncpy(to, k.name.c_str(), static_cast<size_t>(n));
}
void kpi_proc_signal(int pid, int signal) {
    assert(pid == k.pid && signal == 9);
    ++k.killed;
}
int kpi_get_system_inshutdown() {
    return 0;
}
int kpi_reboot_kernel(int how, const char *) {
    assert(how == 0);
    return ++k.reboots, 16;
}
void malum_darwin_iolog_tramp(const char *format, const uint64_t *, size_t) {
    k.log += format;
}
}

namespace {
void drive(uint32_t seconds) {
    g = {};
    k.killed = k.reboots = k.end_runs = 0;
    k.log.clear();
    k.end_us = k.now_us + seconds * 1000000ull;
    int32_t held = opened();
    assert(held == k.pid);
    k.second = [&held, left = 0u, seen = 0]() mutable {
        if (k.killed != seen && k.dies) { /* launchd starts it again */
            seen = k.killed;
            closed(held);
            assert(g.open == 0u);
            held = 0;
            left = 3u;
        }
        if (left && !--left) {
            ++k.pid;
            held = opened();
            k.waiting = false;
        }
        if (held && g.clients > 1u) swapped();
    };
    start();
}
uint64_t word(uint32_t at) {
    return cr_get(g_memory, at);
}

void driver() {
    cr_new_page(g_memory);
    drive(3600u); /* a still picture */
    assert(!k.killed && !k.reboots && !word(CR_FREEZE));

    k.waiting = true;
    drive(3600u);
    assert(k.killed == 1 && !k.reboots && word(CR_FREEZE) == CR_FROZEN + static_cast<uint32_t>(Why::Picture));
    assert(k.log.find("shows its desktop") != std::string::npos);

    /* Messages only. */
    cr_set(g_memory, CR_FREEZE, 0u);
    k.mode = 1;
    k.waiting = true;
    drive(3600u);
    assert(!k.killed && !k.reboots && !word(CR_FREEZE) && k.log.find("only a message") != std::string::npos);
    k.mode = 0;
    drive(3600u);
    assert(!k.killed && k.log.empty());
    k.mode = 2;

    /* It does not die: two restarts in a row, no third. Each comes to no end here, so the watchdog is asked. */
    k.dies = false;
    for (const int restarts : {1, 1, 0}) {
        k.waiting = true;
        drive(3600u);
        assert(k.killed == 1 && k.reboots == restarts && k.end_runs == restarts);
    }
    assert(word(CR_RESTARTS) == 2u && k.log.find("IT STAYS") != std::string::npos);
    /* A quarter of an hour that is good, and they are forgotten. */
    k.waiting = false;
    drive(800u);
    assert(word(CR_RESTARTS) == 2u);
    drive(1000u);
    assert(word(CR_RESTARTS) == 0u);

    /* Without the page nobody could count: no restart. */
    k.page = false;
    k.waiting = true;
    drive(3600u);
    assert(k.killed == 1 && !k.reboots);
    k.page = true;

    /* Another program under the number of the one that has gone is left alone. */
    k.dies = true;
    k.waiting = true;
    g = {};
    k.killed = k.reboots = 0;
    k.end_us = k.now_us + 3600000000ull;
    assert(opened() == k.pid);
    k.name = "mds";
    assert(opened() == 0 && g.open == 1u);
    k.second = [] {};
    start();
    assert(!k.killed && k.reboots == 1);
    k.name = "WindowServer";
    cr_set(g_memory, CR_RESTARTS, 0u);

    /* The pretended faults. */
    k.waiting = false;
    for (const auto &[sim, kills, restarts] :
         {std::array{1, 1, 0}, std::array{2, 1, 0}, std::array{3, 0, 1}, std::array{4, 1, 1}}) {
        k.sim = sim;
        drive(1200u);
        assert(k.killed == kills && k.reboots == restarts);
        cr_set(g_memory, CR_RESTARTS, 0u);
    }
}
} // namespace

int main() {
    quiet();
    faults();
    moves();
    driver();
    std::puts("ok");
    return 0;
}
