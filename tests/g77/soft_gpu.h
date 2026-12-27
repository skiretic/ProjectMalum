// A software Mali-G77 for tests on the host: the job manager and MMU of model.h, plus vertex, tiler
// and fragment work. It follows the job chains and descriptors in the memory the GPU would see, and runs
// the shaders' NIR as the code generator got it. What it does not show: whether the generated machine code
// is right, what the hardware thinks of the descriptors beyond the fields checked here, and speed.
#pragma once
#include "model.h"
struct nx_program;

namespace g77 {
struct SoftGpu : Model {
    using Model::Model;
    ~SoftGpu();
    void program(u64 code, nx_program *p); // the shader whose machine code is at this address
    bool shade(unsigned as, u64 job, unsigned type, u32 *status, u64 *bad) override;
    void translations_dropped() override { memset(cache_, 0, sizeof(cache_)); }

    // counted since the start
    u64 vertices = 0, primitives = 0, quads = 0, pixels = 0, tiles_loaded = 0, tiles_stored = 0, tiles_visited = 0;
    u64 heap_peak = 0;

    struct Fault { u64 va; };
    void get(u64 va, void *to, size_t n);
    void put(u64 va, const void *from, size_t n);
    template <class T> T get(u64 va) { T t; get(va, &t, sizeof(t)); return t; }
    nx_program *find(u64 code) const;
    unsigned as_ = 0;

    struct Primitive { u64 dcd, packet[3]; u32 x0, y0, x1, y1; bool varyings; };
    std::map<u64, std::vector<Primitive>> lists; // by the number put into the tiler context
    u64 next_list = 1;

private:
    void vertex_job(u64 job, u32 *status);
    void fragment_job(u64 job, u32 *status);
    void *page(u64 va, bool wr);
    struct Entry { u64 tag; char *host; };
    Entry cache_[8192] = {};
    std::map<u64, nx_program *> programs_;
};
} // namespace g77
