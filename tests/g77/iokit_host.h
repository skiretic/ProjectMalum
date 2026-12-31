// SPDX-License-Identifier: MIT
// The kernel's side of the plug-in on the host: IOKit's user client calls answered by g77_service on the
// software GPU. mfv3d_iokit.c runs unchanged on top of it.
#pragma once
#include "g77_service.hpp"
#include "soft_gpu.h"
#include <functional>
#include <memory>
#include <mutex>

bool watch_caches();
struct HostMemory : g77::Memory, g77::Platform { // TableMemory twice: Platform's is forwarded
    struct Block { std::vector<uint8_t> ram, shadow; uint8_t *cpu; g77::u64 bytes; g77::u64 pa; void *surface = nullptr; unsigned users = 1; bool cleaned_here = false, texture = false; g77::u64 clean_by = 0, other_by = 0; }; // the last jobs that called it clean, and that did not
    bool import(unsigned id, g77::Pages &out); // an IOSurface; for coherent memory
    std::map<g77::u64, std::unique_ptr<Block>> blocks; // by physical address
    g77::u64 next = 0x800000000ull, live_bytes = 0, synced_bytes = 0, cleaned_here = 0;
    std::map<std::pair<g77::u64, bool>, g77::u64> cleans; // how often a buffer of that size (is it a surface?) was cleaned as a whole or in part
    bool coherent = false; // the GPU sees what the CPU has: for a finished plug-in, whose cache instructions nobody sees here
    // the kext's spin lock: held around the hardware, never where the kernel may sleep or be busy for long
    bool gpu_locked = false;
    std::function<void()> during_sync; // something else happens on the machine
    void lock_gpu() override { CHECK(!gpu_locked); gpu_locked = true; }
    void unlock_gpu() override { CHECK(gpu_locked); gpu_locked = false; }
    std::function<void()> asleep; // what happens meanwhile
    unsigned sleeps = 0;
    void sleep_ms() override { CHECK(!gpu_locked); sleeps++; if (asleep) asleep(); }
    HostMemory() : Memory(8192) {}
    g77::u64 alloc() override { return Memory::alloc(); }
    void free(g77::u64 pa) override { Memory::free(pa); }
    g77::u64 *at(g77::u64 pa) override { return Memory::at(pa); }
    void clean(g77::u64 *e, size_t n) override { Memory::clean(e, n); }
    void *gpu(g77::u64 pa) override;
    bool allocate(g77::u64 bytes, g77::Pages &out) override;
    void release(const g77::Pages &p) override;
    g77::u64 segment(const g77::Pages &p, g77::u64 offset, g77::u64 *bytes) override;
    void clean_invalidate(const g77::Pages &p, g77::u64 offset, g77::u64 bytes) override;
    void look_for_unclean(const g77::Pages &p, g77::u64 job);
    unsigned unclean = 0;
    void clean_here(const void *at, size_t bytes); // by the program itself: written lines go to memory, the copy stays
};
struct Host {
    HostMemory memory;
    g77::SoftGpu soft{memory};
    struct Forward : g77::Events {
        g77::Service *to = nullptr;
        void job_finished(g77::Slot s, g77::u32 n, void *c, g77::u32 st) override { to->job_finished(s, n, c, st); }
        void mmu_fault(unsigned as, g77::u32 st, g77::u64 a) override { to->mmu_fault(as, st, a); }
    } events;
    struct Registers : g77::Io { // only under the lock
        Host &h;
        explicit Registers(Host &host) : h(host) {}
        g77::u32 read(g77::u32 r) override { CHECK(h.memory.gpu_locked); return h.soft.read(r); }
        void write(g77::u32 r, g77::u32 v) override { CHECK(h.memory.gpu_locked); h.soft.write(r, v); }
        void delay_us(g77::u32 n) override { h.soft.delay_us(n); }
    } registers{*this};
    g77::Gpu gpu{registers, events};
    g77::Service service{gpu, memory};
    std::recursive_mutex lock;
    unsigned seed = 1;
    Host();
    bool step(unsigned slot);
    void named(const g77::u32 *handles, g77::u32 count, g77::u32 flags, g77::u64 job); // which buffers it calls clean
    void progress_to(g77::u64 number); // until that job is done, and no further
    void tell_failure();
    g77::u64 failure_told = 0;
    void progress(bool all); // the hardware goes on; all: until nothing is left
};
Host &host();
