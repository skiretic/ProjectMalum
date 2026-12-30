// SPDX-License-Identifier: MIT
#pragma once
/* The accelerator that WindowServer draws through once the Mali-G77 runs: mt6893_gpu_client.cpp. */
#include "g77_jm.hpp"
#include "irq_kernel.hpp"
#include "vma2_kpi.hpp"

namespace malum::mt6893_gpu {

struct ClientHardware {
    g77::Gpu *gpu;    /* started, no address space bound */
    KernelWait *lock; /* the interrupt handlers' */
    bool interrupts;  /* false: the client's thread asks the GPU */
    bool simulated;   /* a software GPU: seconds for a picture, and shaders carry their NIR (mfv9_shader.c) */
    uint32_t
        failures;    /* so many failed jobs switch the GPU off until the next start; 0: any number is fine */
    bool tests_only; /* no display: for root's test programs, and no Metal plug-in is named */
    uint32_t desktop_fault; /* a test: so many seconds after the start four of the desktop's jobs fail, and four more two
                               minutes later; 0: never */
    void (*poll)();  /* handles what the GPU reports; called with the lock held */
};

/* Takes the GPU over and publishes the service. `events` is where the GPU's reports go. False: nothing is published. */
bool start_accelerator(const ClientHardware &hardware, g77::Events *&events) noexcept;
/* From the interrupt handlers, after the GPU's: a job may have ended. */
void accelerator_interrupt(bool always) noexcept; /* always: not only when a whole job has ended */
/* At the end of each time that the lock is held, since `entered`: how long the GPU works and the lock is taken. */
void accelerator_account(uint64_t entered) noexcept;
/* What the last `us` cost, in the log. */
void report_load(uint64_t us, uint64_t pictures) noexcept;
/* The GPU's clock now; 0: unknown (mt6893_gpu.cpp). */
uint32_t clock_khz() noexcept;
/* For the halt: takes no more jobs, and waits for those it has. False: some are still running. */
bool drain_accelerator(uint32_t wait_ms) noexcept;

/* The display driver's one job: a landscape picture, turned onto the upright panel (mt6893_turn.hpp). */
struct TurnRequest {
    IOSurface *surface; /* the picture; what the GPU drew of it before is waited for by the GPU itself */
    uint64_t offset;    /* of the first pixel */
    uint32_t pitch;
    bool half;                   /* RGBA half floats, else B, G, R, A bytes */
    uint64_t panel, panel_bytes; /* physical memory that holds all panel buffers */
    uint64_t panel_offset;       /* of the one to draw */
    uint32_t panel_pitch;
};
/* Is there a GPU to do it? Not before the accelerator runs, not after it was given up, not with malum_display_gpu=0. */
bool can_turn() noexcept;
/* One at a time, from a thread that may sleep. True: the whole panel buffer is in memory. False: nobody knows what is in it.
 * `handed_over`: when the CPU was done with it (now_usec()); after that it only waited. */
bool turn(const TurnRequest &request, uint64_t &handed_over) noexcept;
/* The display has a picture, from WindowServer's swap until let_go() with the number returned, which comes before the surface is
 * released. Nobody may draw into it meanwhile; the log counts who does. 0: nobody counts. */
uint64_t hand_over(const void *surface) noexcept;
void let_go(uint64_t number) noexcept;
/* Now and then: gives surfaces back that were not shown for some seconds. */
void turn_idle() noexcept;

} // namespace malum::mt6893_gpu
