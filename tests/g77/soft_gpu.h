// SPDX-License-Identifier: MIT
// A software Mali-G77 for tests on the host: the job manager and MMU of model.h, plus vertex, tiler,
// fragment and compute work. It follows the job chains and descriptors in the memory the GPU would see, and runs
// the shaders' NIR as the code generator got it. What it does not show: whether the generated machine code
// is right, what the hardware thinks of the descriptors beyond the fields checked here, and speed.
#pragma once
#include "model.h"
#include <functional>
#include <mutex>
struct nx_program;

namespace g77 {
struct SoftGpu : Model {
    using Model::Model;
    ~SoftGpu();
    bool shade(unsigned as, u64 job, unsigned type, u32 *status, u64 *bad) override;
    void translations_dropped() override { for (auto &w : workers_) memset(w.cache, 0, sizeof(w.cache)); }

    // counted since the start
    u64 vertices = 0, extra_vertices = 0, groups = 0, primitives = 0, quads = 0, pixels = 0, tiles_loaded = 0, tiles_stored = 0, tiles_visited = 0, instructions = 0;
    u64 heap_peak = 0, heaps_full = 0;
    enum { MaxThreads = 8 };
    // that draw; the result is the same with any number
    unsigned threads = getenv("G77_THREADS") ? (unsigned)atoi(getenv("G77_THREADS")) : 1;

    struct Fault { u64 va; };
    void get(u64 va, void *to, size_t n);
    void put(u64 va, const void *from, size_t n);
    template <class T> T get(u64 va) { T t; get(va, &t, sizeof(t)); return t; }
    nx_program *find(u64 descriptor); // of a shader program: its NIR lies behind it (mfv9_private.h)
    unsigned as_ = 0;

    struct Primitive { u64 dcd, packet[3]; u32 x0, y0, x1, y1; bool varyings; u32 stride; bool line; float point = 0, /* its size */ width = 0; /* a line's */ int provokes = 0; /* the corner that flat values are from */ };
    std::map<u64, std::vector<Primitive>> lists; // by the number put into the tiler context
    u64 next_list = 1;

private:
    void vertex_job(u64 job, u32 *status);
    void fragment_job(u64 job, u32 *status);
    void compute_job(u64 job, u32 *status);
    void *page(u64 va, bool wr);
    struct Entry { u64 tag; char *host; };
    struct Worker { // what a thread has for itself
        Entry cache[8192] = {};
        std::map<u64, nx_program *> programs; // by the hash of the NIR; each holds the values of its running quad
        u64 quads = 0, pixels = 0, loaded = 0, stored = 0;
    };
    Worker workers_[MaxThreads];
    std::mutex tables_; // translate() keeps what it finds
    static thread_local unsigned self_;
    void strips(u32 first, u32 last, u32 *status, const std::function<void(u32 ty0, u32 ty1, u32 *status)> &f);

public:
    Worker &worker() { return workers_[self_]; }
};
} // namespace g77
