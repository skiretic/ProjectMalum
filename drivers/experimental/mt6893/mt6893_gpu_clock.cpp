// SPDX-License-Identifier: MIT
/* The clock of the Mali-G77, once the accelerator runs. mt6893_gpu.cpp leaves it at 350 MHz.
 *
 *   malum_gpu_clock=1   it follows the load, 350 to 836 MHz, and the heat (mt6893_gpu_clock_policy.hpp)
 *   malum_gpu_clock=2   test: every step up and down again, with known answers at each
 *   malum_gpu_clock=3   test: many changes while jobs run, then malum_gpu_clock_s seconds (180) of load at the last step
 *   malum_gpu_clock=4   no change of the clock: a job that is known to work turns into the load of the tests, one thing at a time
 *   malum_gpu_clock=5   the same, but only: when does the GPU see what the CPU has written, and the CPU what the GPU has?
 *
 * The tests need an image without a display, and a kext without radio drivers: there is no room for both. Test programs of the image take turns with them: a program that opens the GPU for the
 * first time waits for its turn, and a turn ends when "device-compositor" comes again after "device-kernels". The first thing that is
 * not right ends a test: back to 350 MHz, and the device restarts. */

#include "irq_kernel.hpp"
#include "malum_platform.hpp"
#include "mt6893_gpu_burn.hpp"
#include "mt6893_gpu_clock.hpp"
#include "mt6893_gpu_clock_policy.hpp"
#include "mt6893_safety.hpp"
#include "mt6893_screen_off.hpp"

namespace malum::mt6893_gpu {
namespace {

[[maybe_unused]] constexpr uint32_t kFollow = 1u, kStepTest = 2u, kJobTest = 4u,
                                    kMemoryTest = 5u; /* 3: many changes */
constexpr uint32_t kIdlePeriods = 50u;                /* then the thread sleeps until a job comes */
constexpr uint32_t kOldMs =
    5000u; /* a reading: the safety layer looks once a second, a busy bus may hold it up */
[[maybe_unused]] constexpr uint32_t kWidth = 1334u, kHeight = 750u, kPitch = kWidth * 4u,
                                    kPanelPitch = 752u * 4u;

/* One line of the table at the end: the log that outlives the restart keeps its beginning and its end, but not the middle. */
struct Row {
    uint32_t step, khz, each_us, gpu_uv, sram_uv;
    int32_t gpu_mc, soc_mc, board_mc, mv, ma;
};
[[maybe_unused]] constexpr uint32_t kRows = 64u;

struct Test {
    Row *rows;
    uint32_t row_count;
    TestBuffer job[2], out[2], turn, picture, panel;
    uint32_t *right; /* the results, once their sum was right */
    bool simulated, as_cpu;
    uint32_t jobs, steps, slowest_us, programs;
    int32_t most_gpu_mc, most_soc_mc;
    uint32_t random;
    const char *why;
};

uint32_t g_mode;   /* atomic, like the others that more than one thread sees */
uint32_t g_asleep; /* the governor waits for a job */
DeviceInterrupt g_wake;
uint32_t
    g_gate; /* 0: a turn's first program waits, 1: one turn may go on, 2: all, kClosed: none, the test is over */
constexpr uint32_t kClosed = 3u;
[[maybe_unused]] uint32_t g_seen;    /* 1: the compositor's program came in this turn, 2: and the kernels' */
[[maybe_unused]] uint32_t g_waiting; /* a program is at the gate */
[[maybe_unused]] uint32_t g_opened_ms; /* the last program that began */
Test g_test;

uint32_t load(const uint32_t &v) noexcept {
    return __atomic_load_n(&v, __ATOMIC_ACQUIRE);
}
void store(uint32_t &v, uint32_t to) noexcept {
    __atomic_store_n(&v, to, __ATOMIC_RELEASE);
}

uint32_t argument(const char *name, uint32_t fallback) noexcept {
    int value = 0;
    return kpi_PE_parse_boot_argn(name, &value, sizeof(value)) ? static_cast<uint32_t>(value) : fallback;
}
constexpr uint32_t mhz(uint32_t step) noexcept {
    return kSteps[step].khz / 1000u;
}

/* ---- following the load ---- */

int32_t hottest(const mt6893_safety::Reading &r) noexcept {
    int32_t mc = r.soc_mc;
    for (const int32_t gpu : r.gpu_mc)
        if (gpu > mc) mc = gpu;
    return mc;
}

bool known(const mt6893_safety::Reading &r) noexcept {
    return r.soc_ok && r.exact && r.gpu_mc[0] != mt6893_safety::kNoReading &&
           r.gpu_mc[1] != mt6893_safety::kNoReading;
}

void follow(void *) {
    Governor governor;
    HeatLimit heat(static_cast<int32_t>(argument("malum_safety_c", 105u)) * 1000);
    uint32_t limit = kTopStep, reading_at = ~0u, quiet = 0u, ms_at[kStepCount] = {}, changes = 0u, rests = 0u;
    bool working = false;
    uint64_t seen = now_usec(), busy = busy_us(working), told = seen, looked = 0u;
    const auto to = [&](uint32_t step) {
        if (step == clock_step()) return true;
        ++changes;
        return set_clock_step(step) ==
               Fault::None; /* otherwise it is at 350 MHz, for good, and has said so */
    };
    while (!halting()) {
        const uint32_t ticket = g_wake.ticket();
        if (quiet >= kIdlePeriods) {
            if (!to(0u)) return kpi_IOExitThread();
            store(g_asleep, 1u);
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            if (busy_us(working) == busy && !working) {
                /* A job that lie_down() did not see in the queue finds g_asleep set and signals. */
                const bool lies = mt6893_screen_off::rests(mt6893_screen_off::kGpu) && lie_down();
                do {
                    (void)g_wake.sleep(ticket, 2000000u);
                } while (lies && !halting() && g_wake.ticket() == ticket);
                if (lies) get_up();
                rests += lies;
            }
            store(g_asleep, 0u);
            quiet = 0u;
            seen = now_usec();
            busy = busy_us(working);
        }
        kpi_IOSleep(kPeriodMs);
        const uint64_t now = now_usec(), work = busy_us(working), us = now - seen;
        const uint32_t part = us ? static_cast<uint32_t>((work - busy) * 1000u / us) : 0u;
        quiet = work == busy && !working ? quiet + 1u : 0u;
        ms_at[clock_step()] += static_cast<uint32_t>(us / 1000u);
        seen = now;
        busy = work;
        if (now - looked >= 250000u) {
            looked = now;
            const mt6893_safety::Reading r = mt6893_safety::last_reading();
            const bool fresh = r.now_ms - r.at_ms < kOldMs;
            if (!g_test.simulated && (r.at_ms != reading_at || !fresh))
                limit = heat.reading(fresh && known(r), hottest(r));
            reading_at = r.at_ms;
        }
        if (!to(governor.next(clock_step(), part, limit))) return kpi_IOExitThread();
        if (now - told >= 60000000u) {
            told = now;
            klog("[MT6893-GPU] clock: %u changes; ms at 350 MHz %u, 390 %u, 451 %u, 492 %u, 553 %u, 614 %u, "
                 "675 %u, 715 %u, 755 %u, 795 %u, "
                 "836 %u; limit %u MHz\n",
                 changes, ms_at[0], ms_at[1], ms_at[2], ms_at[3], ms_at[4], ms_at[5], ms_at[6], ms_at[7],
                 ms_at[8], ms_at[9], ms_at[10], mhz(limit));
            if (const Drains d = drains(); d.count)
                klog("[MT6893-GPU] clock: kept idle for %u changes since the start, not in time %u, longest "
                     "%llu us\n",
                     d.count, d.late, d.longest_us);
            if (rests) klog("[MT6893-GPU] cores: off %u times since the start\n", rests);
            mem_zero(ms_at, sizeof(ms_at));
            changes = 0u;
        }
    }
    kpi_IOExitThread();
}

#ifndef MALUM_WIFI
/* ---- the tests ---- */

bool stop(const char *why) noexcept {
    if (!g_test.why) g_test.why = why;
    return false;
}

/* Everything that ends a test and is no result of a job. */
bool all_well(bool jobs_may_fail = false) noexcept {
    Test &t = g_test;
    if (t.why) return false;
    if (halting()) return stop("macOS is stopping");
    if (jobs_may_fail ? !test_alive() : !test_healthy())
        return stop("a job has failed, or the GPU was reset");
    const mt6893_safety::Reading r = mt6893_safety::last_reading();
    if (t.simulated) return true;
    if (hottest(r) > t.most_gpu_mc) t.most_gpu_mc = hottest(r);
    if (r.soc_mc > t.most_soc_mc) t.most_soc_mc = r.soc_mc;
    const TestReading now{
        r.now_ms - r.at_ms < kOldMs, r.soc_ok,   r.exact, r.board_ok, r.battery_ok, r.soc_mc,
        {r.gpu_mc[0], r.gpu_mc[1]},  r.board_mc, r.mv};
    const char *why = test_limit(now);
    return why ? stop(why) : true;
}

bool to_step(uint32_t step) noexcept {
    return set_clock_step(step) == Fault::None || stop("a change of the clock failed");
}

bool prepare() noexcept {
    Test &t = g_test;
    const uint32_t bytes = mt6893_burn::words(t.simulated) * 4u;
    t.right = static_cast<uint32_t *>(kpi_IOMallocData(bytes));
    t.rows = static_cast<Row *>(kpi_IOMallocData(kRows * sizeof(Row)));
    if (!t.right || !t.rows || !test_buffer(mt6893_turn::kBytes, t.turn) ||
        !test_buffer(uint64_t{kPitch} * kHeight, t.picture) ||
        !test_buffer(uint64_t{kPanelPitch} * kWidth, t.panel))
        return stop("no memory");
    for (uint32_t i = 0u; i < 2u; ++i) {
        if (!test_buffer(mt6893_burn::kBytes, t.job[i]) || !test_buffer(bytes, t.out[i]))
            return stop("no memory");
    }
    for (uint32_t i = 0u; i < kWidth * kHeight; ++i)
        reinterpret_cast<uint32_t *>(t.picture.at)[i] = i * 2654435761u;
    test_sync(t.picture);
    mt6893_turn::write_programs(t.turn.at, t.turn.va);
    return true;
}

/* The GPU writes the end of a job into its own memory, so it is written anew each time. */
uint64_t burn_begin(uint32_t i) noexcept {
    Test &t = g_test;
    auto *out = reinterpret_cast<uint32_t *>(t.out[i].at);
    for (uint32_t w = 0u; w < mt6893_burn::words(t.simulated); w += 16u)
        out[w] = 0u;
    mt6893_burn::write(t.job[i].at, t.job[i].va, t.out[i].va, t.simulated);
    test_sync(t.job[i]);
    test_sync(t.out[i]);
    return test_submit(t.job[i], &t.out[i], 1u);
}
bool burn_end(uint32_t i, uint64_t number) noexcept {
    Test &t = g_test;
    if (!test_wait(number)) {
        test_sync(t.job[i]);
        const auto *job = reinterpret_cast<const uint32_t *>(t.job[i].at + mt6893_turn::kJobAt);
        klog("[GPU-CLOCK] load job %u: status %#x, at %#x %#x, header %#x; sizes %#x, tasks %#x, groups %u "
             "%u %u\n",
             static_cast<uint32_t>(number), job[0], job[3], job[2], job[4], job[8], job[9], job[10], job[11],
             job[12]);
        return stop("a load job failed or did not end");
    }
    test_sync(t.out[i]);
    ++t.jobs;
    const auto *out = reinterpret_cast<const uint32_t *>(t.out[i].at);
    const uint32_t count = mt6893_burn::words(t.simulated);
    if (t.jobs ==
        1u) { /* at 350 MHz, which is known to be good: from now on each word is compared with these */
        const uint32_t sum = mt6893_burn::sum(out, count);
        t.as_cpu = sum == mt6893_burn::right_sum(t.simulated);
        klog("[GPU-CLOCK] load job: sum %#x, the CPU's is %#x%s\n", sum, mt6893_burn::right_sum(t.simulated),
             t.as_cpu ? "" : ": DIFFERENT, so jobs are only compared with this one");
        mem_copy(t.right, out, count * 4u);
        return true;
    }
    uint32_t wrong = 0u, first = 0u;
    for (uint32_t w = 0u; w < count; ++w)
        if (out[w] != t.right[w] && !wrong++) first = w;
    if (!wrong) return true;
    klog("[GPU-CLOCK] WRONG RESULTS at %u MHz: %u of %u words, the first is %u: %#x instead of %#x\n",
         mhz(clock_step()), wrong, count, first, out[first], t.right[first]);
    return stop("wrong results");
}

/* Two jobs in the queue all the time, so that the GPU's cycles never stop. The clock is the fastest of the 30 ms pieces: a piece in
 * which the GPU had to wait shows less. */
bool burn(uint32_t ms, uint32_t &khz, uint32_t &each_us) noexcept {
    const uint64_t start = now_usec();
    uint64_t number[2] = {burn_begin(0u), burn_begin(1u)};
    Cycles piece = read_cycles(true);
    piece = read_cycles(false);
    uint32_t done = 0u;
    khz = 0u;
    for (bool last = false; !last; ++done) {
        const uint32_t which = done & 1u;
        if (!burn_end(which, number[which]) || !all_well()) return false;
        const Cycles now = read_cycles(false);
        if (const uint64_t us = now.at - piece.at; us >= 30000u) {
            const uint32_t measured = static_cast<uint32_t>((now.cycles - piece.cycles) * 1000u / us);
            if (measured > khz) khz = measured;
            piece = now;
        }
        last = now_usec() - start >= ms * 1000u;
        if (last) {
            if (!burn_end(which ^ 1u, number[which ^ 1u])) return false;
            ++done;
        } else {
            number[which] = burn_begin(which);
        }
    }
    each_us = static_cast<uint32_t>((now_usec() - start) / done);
    return true;
}

/* The display driver's own job, 4 MB in and 4 MB out. */
bool turn_picture() noexcept {
    Test &t = g_test;
    kpi_bzero(t.panel.at, uint64_t{kPanelPitch} * kWidth);
    mt6893_turn::write_job(t.turn.at, t.turn.va, {t.picture.va, kPitch, t.panel.va, kPanelPitch, false});
    test_sync(t.turn);
    test_sync(t.panel);
    const TestBuffer use[] = {t.picture, t.panel};
    if (!test_wait(test_submit(t.turn, use, 2u))) return stop("a turning job failed or did not end");
    test_sync(t.panel);
    uint32_t wrong = 0u;
    for (uint32_t row = 0u; row < kWidth; ++row) {
        const auto *line = reinterpret_cast<const uint32_t *>(t.panel.at + row * kPanelPitch);
        for (uint32_t col = 0u; col < kHeight; ++col)
            wrong += line[col] != (((kHeight - 1u - col) * kWidth + row) * 2654435761u | 0xFF000000u);
    }
    if (!wrong) return true;
    klog("[GPU-CLOCK] WRONG PICTURE at %u MHz: %u pixels\n", mhz(clock_step()), wrong);
    return stop("a wrong picture");
}

/* Between the turns nothing says that a program found a wrong picture, but then none comes any more. */
constexpr uint32_t kProgramMs = 120000u;
bool programs_go_on() noexcept {
    const uint32_t opened = load(g_opened_ms); /* first: a program may begin right now */
    return static_cast<uint32_t>(now_usec() / 1000u) - opened < (g_test.simulated ? 15u : 1u) * kProgramMs ||
           stop("the test programs do not go on: see [gclk] above");
}

/* The image's programs draw and calculate, and compare that themselves. One that fails says so in the log, and none comes after it. */
bool programs(uint32_t seconds) noexcept {
    const auto wait = [&](auto until) {
        for (uint32_t ms = 0u; !until(); ms += 100u) {
            if (!all_well()) return false;
            if (ms >= seconds * 1000u) return stop("the test programs do not go on: see [gclk] above");
            kpi_IOSleep(100u);
        }
        return true;
    };
    if (!wait([] { return load(g_waiting) != 0u; })) return false;
    store(g_seen, 0u);
    store(g_gate, 1u);
    if (!wait([] { return load(g_waiting) == 0u; })) return false;
    if (!wait([] { return load(g_gate) == 0u && load(g_waiting) != 0u; })) return false;
    ++g_test.programs;
    return true;
}

/* `each_us` 0: nothing was measured. */
bool look(const char *when, uint32_t khz, uint32_t each_us) noexcept {
    const uint32_t step = clock_step();
    const Fault f = check_clock();
    const ClockReading c = read_clock();
    const mt6893_safety::Reading r = mt6893_safety::last_reading();
    klog("[GPU-CLOCK] %s: %u MHz: PLL %u kHz, measured %u kHz; GPU supply %u uV, SRAM %u uV, %s; job %u us; "
         "GPU %d %d, chip %d, board %d, "
         "%d mV %d mA, fan %u\n",
         when, mhz(step), c.pll_khz, khz, c.gpu_uv, c.sram_uv, f == Fault::None ? "right" : name(f), each_us,
         r.gpu_mc[0], r.gpu_mc[1], r.soc_mc, r.board_mc, r.mv, r.ma, r.duty);
    if (g_test.row_count < kRows && each_us)
        g_test.rows[g_test.row_count++] = {step,      khz,
                                           each_us,   c.gpu_uv,
                                           c.sram_uv, r.gpu_mc[0] > r.gpu_mc[1] ? r.gpu_mc[0] : r.gpu_mc[1],
                                           r.soc_mc,  r.board_mc,
                                           r.mv,      r.ma};
    if (f != Fault::None) return stop("clock or supplies are not what was set");
    const uint32_t want = kSteps[step].khz;
    if (g_test.simulated || !each_us) return true;
    if (!khz) return stop("the GPU's cycle counter stands still");
    if (khz > want + want / 200u || khz < want - want / 25u)
        return stop("the measured clock is not the one that was set");
    return true;
}

bool test_steps() noexcept {
    for (uint32_t n = 0u; n < 2u * kStepCount - 1u; ++n) {
        const uint32_t step = n < kStepCount ? n : 2u * kTopStep - n;
        klog("[GPU-CLOCK] step %u of %u: %u MHz, %u uV\n", n + 1u, 2u * kStepCount - 1u, mhz(step),
             kSteps[step].uv);
        uint32_t khz = 0u, each_us = 0u;
        if (!all_well() || !to_step(step) || !burn(2000u, khz, each_us) || !look("under load", khz, each_us))
            return false;
        for (uint32_t i = 0u; i < 3u; ++i)
            if (!turn_picture()) return false;
        if (g_test.simulated && step % kTopStep) continue; /* the software GPU takes minutes */
        if (!programs(g_test.simulated ? 1800u : 120u)) return false;
        if (!all_well() || !look("after the programs", 0u, 0u)) return false;
        ++g_test.steps;
    }
    return true;
}

bool test_changes(uint32_t seconds) noexcept {
    Test &t = g_test;
    uint32_t khz = 0u, each_us = 0u;
    if (!burn(1000u, khz, each_us) || !look("before", khz, each_us)) return false;
    store(g_opened_ms, static_cast<uint32_t>(now_usec() / 1000u));
    store(g_gate, 2u); /* the programs go on at the same time, all the time */
    const uint64_t start = now_usec();
    uint32_t changes = 0u, shown = 0u;
    for (uint64_t now = start; now - start < 60000000u; now = now_usec()) {
        const uint64_t first = burn_begin(0u), second = burn_begin(1u);
        for (uint32_t i = 0u; i < 3u; ++i, ++changes) { /* while they run */
            t.random = t.random * 1664525u + 1013904223u;
            if (!to_step((t.random >> 16) % kStepCount)) return false;
        }
        if (!burn_end(0u, first) || !burn_end(1u, second) || !all_well() || !programs_go_on()) return false;
        if (now - start >= (shown + 1u) * uint64_t{10000000}) {
            klog("[GPU-CLOCK] %u s: %u changes, %u load jobs right\n", ++shown * 10u, changes, t.jobs);
            if (check_clock() != Fault::None) return stop("clock or supplies are not what was set");
        }
    }
    klog("[GPU-CLOCK] changes: %u while jobs ran, all right\n", changes);
    if (!to_step(kTopStep)) return false;
    for (uint32_t s = 0u; s < seconds; s += 5u) {
        if (!burn(5000u, khz, each_us) || !look("long load", khz, each_us) || !turn_picture() ||
            !programs_go_on())
            return false;
    }
    /* A program comes to the gate only when all before it were right. */
    store(g_gate, 0u);
    while (!load(g_waiting)) {
        if (!all_well() || !programs_go_on()) return false;
        kpi_IOSleep(100u);
    }
    ++t.programs;
    if (!to_step(0u) || !burn(1000u, khz, each_us)) return false;
    return look("after", khz, each_us);
}

/* ---- which part of a job does the GPU refuse? ---- */

void show(const char *what, const uint8_t *at, uint32_t words) noexcept {
    const auto *w = reinterpret_cast<const uint32_t *>(at);
    for (uint32_t i = 0u; i < words; i += 8u)
        klog("[GPU-JOB]   %s %u: %#x %#x %#x %#x %#x %#x %#x %#x\n", what, i, w[i], w[i + 1u], w[i + 2u],
             w[i + 3u], w[i + 4u], w[i + 5u], w[i + 6u], w[i + 7u]);
}
/* `code`: where its program begins, 0: it has none. A refused job is a result; only one that does not end stops the test. */
bool try_job(const char *what, const TestBuffer &job, uint32_t code, const mt6893_turn::Program *program,
             const TestBuffer *use, uint32_t count) noexcept {
    Test &t = g_test;
    if (!all_well(true)) return false;
    klog("[GPU-JOB] %u: %s; job at %#x, memory %#x, owner %llu\n", ++t.steps, what, job.va,
         count ? use[0].va : 0u, job.owner);
    show("job", job.at, 32u);
    if (program) {
        show("storage", job.at + mt6893_turn::kStorageAt, 8u);
        show("constants", job.at + mt6893_turn::kFauAt, 16u);
        show("shader", job.at + code + mt6893_turn::descriptor_after(*program), 8u);
        show("code", job.at + code, 8u);
    }
    test_sync(job);
    for (uint32_t i = 0u; i < count; ++i)
        test_sync(use[i]);
    const uint64_t start = now_usec(), number = test_submit(job, use, count);
    const bool good = test_wait(number);
    const uint32_t us = static_cast<uint32_t>(now_usec() - start);
    test_sync(job);
    for (uint32_t i = 0u; i < count; ++i)
        test_sync(use[i]);
    test_report(number);
    show("after", job.at, 8u);
    klog("[GPU-JOB] %u: %s after %u us\n", t.steps, good ? "DONE" : "REFUSED", us);
    t.jobs += good;
    return test_alive() || stop("the GPU was reset");
}

bool test_jobs() noexcept {
    Test &t = g_test;
    static TestBuffer turn, picture, panel;
    if (!test_buffer(mt6893_turn::kBytes, turn, true) ||
        !test_buffer(uint64_t{kPitch} * kHeight, picture, true) ||
        !test_buffer(uint64_t{kPanelPitch} * kWidth, panel, true))
        return stop("no memory");
    mt6893_turn::write_programs(turn.at, turn.va);
    const auto *program = &mt6893_turn::kBytes8;
    const uint32_t at = mt6893_turn::program_at(false), burn_at = mt6893_burn::kProgramAt;
    const TestBuffer &job = t.job[0], &out = t.out[0];
    const auto clear = [&] { kpi_bzero(job.at, mt6893_burn::kBytes), kpi_bzero(out.at, 64u); };
    const auto results = [&](bool few) {
        const auto *w = reinterpret_cast<const uint32_t *>(out.at);
        const uint32_t sum = mt6893_burn::sum(w, mt6893_burn::words(few));
        klog("[GPU-JOB]   results %#x %#x, sum %#x, right is %#x\n", w[0], w[1], sum,
             mt6893_burn::right_sum(few));
        if (sum == mt6893_burn::right_sum(few)) t.as_cpu = true;
    };

    /* a write of one word, as in the driver's own tests */
    clear();
    auto *word = reinterpret_cast<uint32_t *>(job.at);
    g77_job_header(word, G77_JOB_WRITE_VALUE, 1, 0, 0, 0, 0);
    g77_write_value(word, 6u, out.va, 0x6893u);
    if (!try_job("a write", job, 0u, nullptr, &out, 1u)) return false;
    klog("[GPU-JOB]   results %#x\n", *reinterpret_cast<const uint32_t *>(out.at));

    const TestBuffer desktop[] = {picture, panel}, own[] = {t.picture, t.panel};
    const auto pixels = [](const TestBuffer &p) {
        const auto *w = reinterpret_cast<const uint32_t *>(p.at);
        klog("[GPU-JOB]   pixels %#x %#x\n", w[0], w[100]); /* black is 0xff000000 */
    };
    mt6893_turn::write_job(turn.at, turn.va, {picture.va, kPitch, panel.va, kPanelPitch, false});
    if (!try_job("the picture, as the display driver sends it", turn, at, program, desktop, 2u)) return false;
    pixels(panel);
    mt6893_turn::write_job(t.turn.at, t.turn.va, {t.picture.va, kPitch, t.panel.va, kPanelPitch, false});
    if (!try_job("the picture, of an ordinary owner", t.turn, at, program, own, 2u)) return false;
    pixels(t.panel);

    clear();
    mt6893_turn::write_program(job.at, job.va, burn_at, *program, 0x7475726Du);
    const uint32_t copy[] = {t.picture.va, kPitch, t.panel.va, kPanelPitch};
    mt6893_turn::write_run(job.at, job.va, *program, burn_at, copy, mt6893_turn::kGroups);
    if (!try_job("the picture, in the load's memory", job, burn_at, program, own, 2u)) return false;

    /* the same buffer, sizes and groups, only the program is another: its results overlap and are not looked at */
    program = &mt6893_turn::kBurn;
    const uint32_t parameters[] = {t.panel.va, mt6893_turn::kBurnRounds};
    if (!t.simulated) {
        clear();
        mt6893_turn::write_program(job.at, job.va, burn_at, *program, 0x6275726Eu);
        mt6893_turn::write_run(job.at, job.va, *program, burn_at, parameters, mt6893_turn::kGroups);
        if (!try_job("the load's program, with the picture's groups", job, burn_at, program, own, 2u))
            return false;
    }
    for (uint32_t n = 0u; n < (t.simulated ? 1u : 2u); ++n) {
        const bool few = n == 0u;
        clear();
        mt6893_burn::write(job.at, job.va, out.va, few);
        if (!try_job(few ? "the load, two layers" : "the load", job, burn_at, program, &out, 1u))
            return false;
        results(few);
    }
    clear();
    (void)read_cycles(true);
    mt6893_burn::write(job.at, job.va, out.va, t.simulated);
    if (!try_job("the load, with the GPU counting its cycles", job, burn_at, program, &out, 1u)) return false;
    results(t.simulated);
    mt6893_turn::write_job(t.turn.at, t.turn.va, {t.picture.va, kPitch, t.panel.va, kPanelPitch, false});
    if (!try_job("the picture again", t.turn, at, &mt6893_turn::kBytes8, own, 2u)) return false;
    klog("[GPU-JOB] %u of %u jobs done\n", t.jobs, t.steps);
    return t.jobs == t.steps || stop("the GPU refused a job, see [GPU-JOB]");
}

/* ---- who sees whose writes, and when? ---- */

/* Every job writes another number. Memory is read past the CPU's caches, and through them after they were cleaned. */
bool test_memory() noexcept {
    Test &t = g_test;
    const TestBuffer &job = t.job[0], &out = t.out[0], &big = t.panel;
    volatile uint32_t *const raw_job = test_uncached(job), *const raw_out = test_uncached(out);
    if (!raw_job || !raw_out) return stop("no uncached view of the memory");
    auto *const words = reinterpret_cast<uint32_t *>(job.at);
    auto *const result = reinterpret_cast<uint32_t *>(out.at);
    constexpr uint32_t kNever = ~0u, kWays = 5u;
    constexpr const char *kNames[kWays] = {"plain", "4 MB of other memory cleaned before",
                                           "a cache flush job behind it", "the GPU's caches cleaned before",
                                           "5 ms between cleaning and start"};
    uint32_t number = 0x68930000u;
    for (uint32_t n = 0u; n < kWays * 4u; ++n) {
        const uint32_t way = n % kWays, was = result[0];
        if (!all_well(true)) return false;
        kpi_bzero(job.at, 256u);
        result[0] = 0u;
        g77_job_header(words, G77_JOB_WRITE_VALUE, 1, 0, 0, 0, way == 2u ? job.va + 128u : 0u);
        g77_write_value(words, 6u, out.va, ++number);
        if (way == 2u) {
            g77_job_header(words + 32, G77_JOB_CACHE_FLUSH, 2, 1, 0, 0, 0);
            g77_cache_flush(words + 32, 1);
        }
        test_sync(job);
        test_sync(out);
        if (way == 1u) test_sync(big);
        const bool cleaned = way != 3u || clean_gpu_caches();
        if (way == 4u) kpi_IOSleep(5u);
        const uint32_t before = raw_job[12], before_out = raw_out[0];
        const uint64_t start = now_usec();
        const uint64_t id = test_submit(job, &out, 1u);
        const bool good = test_wait(id);
        const uint64_t end = now_usec();
        uint32_t seen[4] = {kNever, kNever, kNever,
                            kNever}; /* result and status in memory; result and status by the caches */
        for (uint32_t us = 0u; us < 20000u; us = static_cast<uint32_t>(now_usec() - end)) {
            const uint32_t raw_result = raw_out[0], raw_status = raw_job[0];
            test_sync(job);
            test_sync(out);
            const bool there[4] = {raw_result == number, raw_status == 1u,
                                   __atomic_load_n(result, __ATOMIC_RELAXED) == number,
                                   __atomic_load_n(words, __ATOMIC_RELAXED) == 1u};
            bool all = true;
            for (uint32_t i = 0u; i < 4u; ++i) {
                if (there[i] && seen[i] == kNever) seen[i] = us;
                all = all && seen[i] != kNever;
            }
            if (all) break;
            kpi_IOSleep(us < 1000u ? 0u : 1u);
        }
        const uint32_t late = raw_out[0];
        const bool gpu = clean_gpu_caches();
        const uint32_t after_gpu = raw_out[0];
        test_sync(big);
        test_sync(out);
        klog("[GPU-MEM] %u, %s: %s after %u us; the number is %#x, in memory before the start %#x, result "
             "was %#x\n",
             n + 1u, kNames[way], good ? "done" : "REFUSED", static_cast<uint32_t>(end - start), number,
             before, before_out);
        klog("[GPU-MEM]   us until seen: result %d, status %d; by the CPU's caches %d, %d. Then %#x, GPU's "
             "caches cleaned%s %#x, CPU's %#x (earlier %#x)\n",
             static_cast<int32_t>(seen[0]), static_cast<int32_t>(seen[1]), static_cast<int32_t>(seen[2]),
             static_cast<int32_t>(seen[3]), late, gpu && cleaned ? "" : " (NO ANSWER)", after_gpu, result[0],
             was);
        if (!good) test_report(id);
        ++t.steps;
        t.jobs += good && seen[0] == 0u && seen[2] == 0u;
    }
    /* the load, whose results fit into the uncached view */
    const uint32_t count = mt6893_burn::words(true);
    static_assert(mt6893_burn::words(true) * 4u <= 0x4000u);
    for (uint32_t n = 0u; n < 4u; ++n) {
        if (!all_well(true)) return false;
        kpi_bzero(job.at, mt6893_burn::kBytes);
        kpi_bzero(out.at, count * 4u);
        mt6893_burn::write(job.at, job.va, out.va, true);
        test_sync(job);
        test_sync(out);
        if (n & 1u) (void)clean_gpu_caches();
        const uint64_t id = test_submit(job, &out, 1u);
        const bool good = test_wait(id);
        const uint32_t raw = mt6893_burn::sum(raw_out, count);
        test_sync(out);
        const uint32_t cached = mt6893_burn::sum(result, count);
        kpi_IOSleep(20u);
        const uint32_t late = mt6893_burn::sum(raw_out, count);
        const bool gpu = clean_gpu_caches();
        const uint32_t after_gpu = mt6893_burn::sum(raw_out, count);
        klog("[GPU-MEM] load%s: %s; sum in memory %#x, by the CPU's caches %#x, 20 ms later %#x, GPU's "
             "caches cleaned%s %#x; right is %#x\n",
             n & 1u ? ", GPU's caches cleaned before" : "", good ? "done" : "REFUSED", raw, cached, late,
             gpu ? "" : " (NO ANSWER)", after_gpu, mt6893_burn::right_sum(true));
        if (!good) test_report(id);
        ++t.steps;
        t.jobs += good && raw == mt6893_burn::right_sum(true);
    }
    klog("[GPU-MEM] %u of %u jobs right at once\n", t.jobs, t.steps);
    return t.jobs == t.steps || stop("memory was not right at once, see [GPU-MEM]");
}

void run_test(void *) {
    Test &t = g_test;
    const uint32_t mode = load(g_mode);
    mt6893_safety::stops_end_run();
    kpi_IOSleep(t.simulated ? 1000u : 12000u); /* some readings of the safety layer */
    klog("[GPU-CLOCK] test %u starts: the chip may get %d C, the board %d\n", mode - 1u, kTestChipMc / 1000,
         kTestBoardMc / 1000);
    const bool passed = all_well(mode >= kJobTest) && prepare() &&
                        (mode == kStepTest     ? test_steps()
                         : mode == kJobTest    ? test_jobs()
                         : mode == kMemoryTest ? test_memory()
                                               : test_changes(argument("malum_gpu_clock_s", 180u)));
    store(g_gate, kClosed);
    const uint32_t at = mhz(clock_step());
    const Fault f = clock_step() ? set_clock_step(0u) : Fault::None;
    if (!passed) klog("[GPU-CLOCK] STOPPED at %u MHz: %s\n", at, t.why ? t.why : "?");
    kpi_IOSleep(500u); /* what the programs still say comes before */
    klog("[GPU-CLOCK] all under load: MHz, measured kHz, job us, GPU uV, SRAM uV, GPU mC, chip mC, board mC, "
         "battery mV, mA\n");
    for (uint32_t i = 0u; i < t.row_count; ++i) {
        const Row &row = t.rows[i];
        klog("[GPU-CLOCK] %u, %u, %u, %u, %u, %d, %d, %d, %d, %d\n", mhz(row.step), row.khz, row.each_us,
             row.gpu_uv, row.sram_uv, row.gpu_mc, row.soc_mc, row.board_mc, row.mv, row.ma);
    }
    const ClockReading c = read_clock();
    klog("[GPU-CLOCK] back at %u MHz%s%s: PLL %u kHz, GPU supply %u uV, SRAM %u uV\n", mhz(clock_step()),
         f == Fault::None ? "" : ", THE LAST CHANGE FAILED: ", f == Fault::None ? "" : name(f), c.pll_khz,
         c.gpu_uv, c.sram_uv);
    klog("[GPU-CLOCK] result: test %u %s. %u load jobs (as on the CPU: %s), %u steps with programs, %u turns "
         "of the programs; hottest: GPU or chip %d, chip %d\n",
         mode - 1u, passed && f == Fault::None ? "PASSED" : "NOT PASSED", t.jobs, t.as_cpu ? "yes" : "NO",
         t.steps, t.programs, t.most_gpu_mc, t.most_soc_mc);
    mt6893_safety::end_run(5u);
    kpi_IOExitThread();
}

bool begins_with(const char *text, const char *with) noexcept {
    while (*with)
        if (*text++ != *with++) return false;
    return true;
}

#else
void run_test(void *) {
    kpi_IOExitThread();
} /* never started */
#endif

} // namespace

void client_opens(const char *program) noexcept {
#ifndef MALUM_WIFI
    if (load(g_mode) < kStepTest) return;
    store(g_opened_ms, static_cast<uint32_t>(now_usec() / 1000u));
    while (load(g_gate) == kClosed && !halting())
        kpi_IOSleep(100u);
    if (begins_with(program, "device-kernels")) return store(g_seen, load(g_seen) | 2u);
    if (!begins_with(program, "device-composito")) return;
    if (load(g_gate) == 1u && load(g_seen) == 3u) store(g_gate, 0u); /* this one begins the next turn */
    if (load(g_gate) == 0u) {
        store(g_waiting, 1u);
        while ((load(g_gate) == 0u || load(g_gate) == kClosed) && !halting())
            kpi_IOSleep(20u);
        store(g_waiting, 0u);
    }
    store(g_seen, load(g_seen) | 1u);
#else
    (void)program;
#endif
}

void clock_wake() noexcept {
    if (load(g_mode) == kFollow && load(g_asleep)) g_wake.signal();
}

void start_clock(bool tests_only, bool simulated) noexcept {
    const uint32_t mode = argument("malum_gpu_clock", 0u);
    if (!mode || mode > kMemoryTest) return;
    if (mode != kFollow && !tests_only) {
        klog("[MT6893-GPU] clock: malum_gpu_clock=%u is a test and needs an image without a display. It "
             "stays at 350 MHz\n",
             mode);
        return;
    }
#ifdef MALUM_WIFI
    if (mode != kFollow) {
        klog("[MT6893-GPU] clock: the tests are not in a kext with radio drivers\n");
        return;
    }
#endif
    g_test.simulated = simulated;
    g_test.random = 0x6893u;
    if (mode == kFollow && !g_wake.enable()) return;
    if (mode >= kJobTest) store(g_gate, kClosed); /* nobody else's jobs */
    store(g_mode, mode);
    if (!kpi_IOCreateThread(mode == kFollow ? follow : run_test, nullptr)) {
        klog("[MT6893-GPU] clock: no thread\n");
        return store(g_mode, 0u);
    }
    if (mode == kFollow) klog("[MT6893-GPU] clock: follows the load, 350 to %u MHz\n", mhz(kTopStep));
}

} // namespace malum::mt6893_gpu
