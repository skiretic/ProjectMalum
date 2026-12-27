#pragma once
/* The accelerator that WindowServer draws through once the Mali-G77 runs: mt6893_gpu_client.cpp. */
#include "g77_jm.hpp"
#include "irq_kernel.hpp"

namespace malum::mt6893_gpu {

struct ClientHardware {
    g77::Gpu *gpu;    /* started, no address space bound */
    KernelWait *lock; /* the interrupt handlers' */
    bool interrupts;  /* false: the client's thread asks the GPU */
    bool simulated;   /* a software GPU: seconds for a picture, and shaders carry their NIR (mfv9_shader.c) */
    uint32_t failures; /* so many failed jobs switch the GPU off until the next start; 0: any number is fine */
    bool tests_only;  /* no display: for root's test programs, and no Metal plug-in is named */
    void (*poll)();   /* handles what the GPU reports; called with the lock held */
};

/* Takes the GPU over and publishes the service. `events` is where the GPU's reports go. False: nothing is published. */
bool start_accelerator(const ClientHardware &hardware, g77::Events *&events) noexcept;
/* From the interrupt handlers, after the GPU's: a job may have ended. */
void accelerator_interrupt() noexcept;
/* At the end of each time that the lock is held, since `entered`: how long the GPU works and the lock is taken. */
void accelerator_account(uint64_t entered) noexcept;
/* What the last `us` cost, in the log. */
void report_load(uint64_t us, uint64_t pictures) noexcept;
/* The GPU's clock now; 0: unknown (mt6893_gpu.cpp). */
uint32_t clock_khz() noexcept;
/* For the halt: takes no more jobs, and waits for those it has. False: some are still running. */
bool drain_accelerator(uint32_t wait_ms) noexcept;

} // namespace malum::mt6893_gpu
