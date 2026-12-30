// SPDX-License-Identifier: MIT
#pragma once
/* The Mali-G77's clock: mt6893_gpu_clock.cpp decides, mt6893_gpu.cpp changes it. */
#include <stdint.h>

namespace malum::mt6893_gpu {

enum class Fault : uint8_t; /* mt6893_gpu_power.hpp */

/* ---- mt6893_gpu.cpp. One thread at a time, and it may sleep. ---- */
/* To a step of kSteps. After a failure the GPU goes to 350 MHz, clock_step() is 0 (or the GPU is given up), and each further change gives the same failure:
 * the supplies are not known any more, and 350 MHz is right with all of them. */
Fault set_clock_step(uint32_t step) noexcept;
uint32_t clock_step() noexcept;
/* With malum_gpu_order=8: changes for which the GPU was kept idle, since the start. `late`: jobs did not end in time; a step up was then
 * left out, a step down made all the same. The longest time without new jobs. For the thread that changes the clock. */
struct Drains {
    uint32_t count, late;
    uint64_t longest_us;
};
Drains drains() noexcept;
/* The shader cores off until get_up(), if no job is queued. Jobs that come meanwhile wait. For the thread that changes the clock: it is told
 * of each job by clock_wake(). */
bool lie_down() noexcept;
void get_up() noexcept;
Fault check_clock() noexcept; /* reads only */
/* What the registers say now; all 0 for a simulated GPU. */
struct ClockReading {
    uint32_t pll_khz, gpu_uv, sram_uv;
};
ClockReading read_clock() noexcept;
/* The GPU's own cycles, and the system's time in us. They count only while a job runs. `start`: a reset has stopped them. */
struct Cycles {
    uint64_t cycles, at;
};
Cycles read_cycles(bool start) noexcept; /* all 0: simulated */
bool halting() noexcept;
/* The GPU writes back and drops its caches, its L2 too. False: it did not say that it is done. Between jobs only. */
bool clean_gpu_caches() noexcept;

/* ---- mt6893_gpu_client.cpp ---- */
/* Its clock is not known and does not change: it stops for good, and a display's pictures come from the CPU. */
void give_up_gpu() noexcept;
uint64_t busy_us(bool &working) noexcept; /* how long the GPU has worked since the start, and does it now? */
struct TestBuffer {
    uint32_t handle, va;
    uint8_t *at;
    uint64_t owner;
};
/* `desktop`: of the owner that turns the pictures, otherwise of an ordinary one. Each has its own address space. */
bool test_buffer(uint64_t bytes, TestBuffer &out, bool desktop = false) noexcept;
void test_sync(const TestBuffer &buffer) noexcept;
/* Its first 16 KB once more, past the CPU's caches; null: no such mapping. Never unmapped. */
volatile uint32_t *test_uncached(const TestBuffer &buffer) noexcept;
uint64_t test_submit(const TestBuffer &job, const TestBuffer *use, uint32_t count) noexcept; /* 0: refused */
bool test_wait(uint64_t number) noexcept;   /* false: failed, or not done in time */
bool test_healthy() noexcept;               /* no job has failed and the GPU was never reset */
bool test_alive() noexcept;                 /* it was never reset or given up */
void test_report(uint64_t number) noexcept; /* what driver and GPU say about the job that ended last */

/* ---- mt6893_gpu_clock.cpp ---- */
/* After the accelerator was published: what the boot argument malum_gpu_clock asks for. */
void start_clock(bool tests_only, bool simulated) noexcept;
/* A program opens a client; in a test it may have to wait for its turn. */
void client_opens(const char *program) noexcept;
/* A job was handed over. From any thread. */
void clock_wake() noexcept;

} // namespace malum::mt6893_gpu
