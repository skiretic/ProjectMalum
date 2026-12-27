// The kernel's side of the plug-in on the host: IOKit's user client calls answered by g77_service on the
// software GPU. mfv3d_iokit.c runs unchanged on top of it.
#pragma once
#include "g77_service.hpp"
#include "soft_gpu.h"
#include <memory>
#include <mutex>

struct HostMemory : g77::Memory, g77::Platform { // TableMemory twice: Platform's is forwarded
    struct Block { std::vector<uint8_t> ram, shadow; uint8_t *cpu; g77::u64 bytes; g77::u64 pa; };
    std::map<g77::u64, std::unique_ptr<Block>> blocks; // by physical address
    g77::u64 next = 0x800000000ull, live_bytes = 0, synced_bytes = 0;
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
};
struct Host {
    HostMemory memory;
    g77::SoftGpu soft{memory};
    struct Forward : g77::Events {
        g77::Service *to = nullptr;
        void job_finished(g77::Slot s, g77::u32 n, void *c, g77::u32 st) override { to->job_finished(s, n, c, st); }
        void mmu_fault(unsigned as, g77::u32 st, g77::u64 a) override { to->mmu_fault(as, st, a); }
    } events;
    g77::Gpu gpu{soft, events};
    g77::Service service{gpu, memory};
    std::recursive_mutex lock;
    unsigned seed = 1;
    Host();
    void progress(bool all); // the hardware goes on; all: until nothing is left
};
Host &host();
