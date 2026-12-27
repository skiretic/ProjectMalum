// Buffers and the job queue (malum-kext/g77_service.cpp) at their edges, on the software GPU: clients that touch what is
// not theirs, buffers released under a running job, a full queue, and a GPU that dies while a job is handed to it.
#include "iokit_host.h"

using namespace g77;

namespace {
constexpr u64 Mine = 1, Other = 2;
Host &h = host();

struct Job { u32 handle, va; };
// a buffer with 'count' chained jobs that do nothing, 128 bytes apart; each is a chain of its own
Job null_jobs(unsigned count) {
    Job j{};
    CHECK(h.service.create(16384, Mine, j.handle, j.va) == Result::Ok);
    Pages *p = h.service.pages(j.handle, Mine);
    u32 *at = (u32 *)((HostMemory::Block *)p->object)->cpu;
    p->cpu_mapped = true;
    for (unsigned i = 0; i < count; i++) g77_job_header(at + i * 32, G77_JOB_NULL, 1, 0, 0, 0, 0);
    CHECK(h.service.sync(j.handle, Mine, 0, 0) == Result::Ok);
    return j;
}
MalumQueuedCl render(const Job &j, bool draws) {
    MalumQueuedCl q = {};
    q.cl.bcl_start = j.va, q.cl.bcl_end = j.va + (draws ? 128 : 0), q.cl.rcl_start = j.va + 128;
    q.flags = MALUM_JOB_CACHE_SYNC, q.bo_count = 1, q.bo_handles[0] = j.handle;
    return q;
}

void owners() {
    const Job j = null_jobs(2);
    u64 number = 0;
    CHECK(!h.service.pages(j.handle, Other) && h.service.sync(j.handle, Other, 0, 0) == Result::NotFound);
    CHECK(h.service.destroy(j.handle, Other) == Result::NotFound && h.service.submit(render(j, true), Other, number) == Result::NotFound);
    CHECK(!h.service.busy());
    u32 handle = 0, va = 0;
    CHECK(h.service.create(4096, Other, handle, va) == Result::Ok);
    h.service.owner_gone(Other);
    CHECK(!h.service.pages(handle, Other) && h.service.pages(j.handle, Mine));
    CHECK(h.service.create(0, Mine, handle, va) == Result::BadArgument && h.service.create(~0ull, Mine, handle, va) == Result::BadArgument);
    MalumQueuedCl q = render(j, true);
    q.cl.rcl_start++;
    CHECK(h.service.submit(q, Mine, number) == Result::BadArgument);
    q = render(j, true), q.bo_count = MALUM_JOB_BUFFERS + 1;
    CHECK(h.service.submit(q, Mine, number) == Result::BadArgument);
    CHECK(h.service.destroy(j.handle, Mine) == Result::Ok);
}

void released_under_a_job() {
    const u32 before = h.service.buffers();
    const Job j = null_jobs(2);
    u64 number = 0;
    CHECK(h.service.submit(render(j, true), Mine, number) == Result::Ok && !h.service.status(number).done);
    CHECK(h.service.destroy(j.handle, Mine) == Result::Ok && !h.service.pages(j.handle, Mine));
    CHECK(h.service.buffers() == before + 1); // the job still uses it
    h.progress(true);
    CHECK(h.service.status(number).done && !h.service.status(number).failed && h.service.buffers() == before);
}

void full_queue() {
    const Job j = null_jobs(2);
    u64 number = 0, last = 0;
    unsigned taken = 0;
    while (h.service.submit(render(j, true), Mine, number) == Result::Ok) taken++, last = number;
    CHECK(taken == Service::Depth, "%u", taken);
    CHECK(h.service.submit(render(j, true), Mine, number) == Result::Busy);
    h.progress(true);
    CHECK(h.service.status(last).done && !h.service.busy());
    CHECK(h.service.submit(render(j, false), Mine, number) == Result::Ok && number == last + 1);
    h.progress(true);
    CHECK(h.service.status(number).done && h.service.destroy(j.handle, Mine) == Result::Ok);
}

// It dies during the cache maintenance of a submit: after the check, before the hardware gets the job.
void dies_in_submit() {
    for (int kind = 0; kind < 3; kind++) {
        const Job j = null_jobs(2);
        u64 number = 0;
        h.memory.during_sync = [] {
            h.memory.lock_gpu();
            h.gpu.halt();
            h.memory.unlock_gpu();
        };
        Result r;
        if (kind == 2) {
            MalumQueuedCsd q = {}; // brings no maintenance, so it dies before: refused
            q.csd.cfg[0] = j.va, q.bo_count = 1, q.bo_handles[0] = j.handle;
            h.memory.during_sync();
            r = h.service.submit(q, Mine, number);
            CHECK(r == Result::Offline);
        } else {
            r = h.service.submit(render(j, kind == 0), Mine, number);
            CHECK(r == Result::Ok);
            h.memory.during_sync = nullptr;
            h.service.collect();
            const Service::Status s = h.service.status(number);
            CHECK(s.done && s.failed && s.failed_last == number && !h.service.busy());
        }
        h.memory.during_sync = nullptr;
        CHECK(h.service.submit(render(j, true), Mine, number) == Result::Offline);
        CHECK(h.service.destroy(j.handle, Mine) == Result::Ok);
        h.memory.lock_gpu();
        CHECK(h.gpu.start() == Gpu::Error::Halted);
        h.gpu.allow_start();
        CHECK(h.gpu.start() == Gpu::Error::None);
        h.memory.unlock_gpu();
    }
    released_under_a_job(); // and it works again
}

// A job faults while a flush waits for the MMU, or has faulted before. The lock is free while the flush waits, so the interrupt
// handler can answer the fault; otherwise the flush does it first. If the job stays all the same, a reset ends it.
void flush_waits() {
    for (int kind = 0; kind < 3; kind++) { // the handler comes; the flush is first; the job stays
        const Job j = null_jobs(3);
        Pages *p = h.service.pages(j.handle, Mine);
        u32 *at = (u32 *)((HostMemory::Block *)p->object)->cpu;
        memset(at, 0, 48);
        g77_job_header(at, G77_JOB_WRITE_VALUE, 1, 0, 0, 0, 0);
        g77_write_value(at, G77_WRITE_U32, 0x1000, 1);
        CHECK(h.service.sync(j.handle, Mine, 0, 0) == Result::Ok);
        u64 number = 0;
        CHECK(h.service.submit(render(j, true), Mine, number) == Result::Ok);
        if (kind) while (!h.soft.mmu_raw) CHECK(h.soft.step(Vertex));
        h.soft.mmu_busy = !kind;
        h.soft.lock_waits = true, h.soft.offs_ignored = kind == 2;
        const u32 resets = h.gpu.resets(), sleeps = h.memory.sleeps;
        h.memory.asleep = [&] {
            if (kind) return;
            while (!h.soft.mmu_raw) CHECK(h.soft.step(Vertex));
            h.memory.lock_gpu();
            h.gpu.mmu_interrupt();
            h.memory.unlock_gpu();
            h.soft.mmu_busy = false;
        };
        const Job k = null_jobs(2);
        CHECK(h.memory.sleeps - sleeps == (kind == 0 ? 1 : kind == 1 ? 0 : 20), "%u", h.memory.sleeps - sleeps);
        CHECK(h.gpu.resets() - resets == (kind == 2));
        h.memory.asleep = nullptr, h.soft.lock_waits = false;
        h.progress(true);
        Service::Failure f{};
        CHECK(h.service.status(number).failed && h.service.failure(number, f) && f.has_address && f.address == 0x1000, "kind %d", kind);
        CHECK(h.service.submit(render(k, true), Mine, number) == Result::Ok);
        h.progress(true);
        CHECK(h.service.status(number).done && !h.service.status(number).failed, "kind %d", kind);
        CHECK(h.service.destroy(j.handle, Mine) == Result::Ok && h.service.destroy(k.handle, Mine) == Result::Ok);
    }
}

// It hangs and does not reset. What it can reach is never given back; what is made afterwards it cannot reach.
void never_resets() {
    const u64 bytes = h.memory.live_bytes;
    const Job j = null_jobs(2);
    Pages *p = h.service.pages(j.handle, Mine);
    u32 *at = (u32 *)((HostMemory::Block *)p->object)->cpu;
    memset(at, 0, 32);
    g77_job_header(at, 126, 1, 0, 0, 0, 0);
    CHECK(h.service.sync(j.handle, Mine, 0, 0) == Result::Ok);
    u64 number = 0;
    CHECK(h.service.submit(render(j, true), Mine, number) == Result::Ok);
    h.progress(true);
    CHECK(h.service.destroy(j.handle, Mine) == Result::Ok && !h.service.status(number).done);
    h.soft.reset_fails = true;
    for (u64 t = 1; t < 5; t++) {
        h.memory.lock_gpu();
        h.gpu.watch(t * 1000000, 500000);
        h.memory.unlock_gpu();
    }
    h.service.collect();
    CHECK(h.soft.s[Vertex].active && h.gpu.stuck() && h.service.status(number).failed);
    CHECK(h.service.lost() == 1 && h.service.buffers() == 0 && h.memory.live_bytes == bytes + 16384);
    const Job k = null_jobs(2);
    // an old translation may be left; it leads to the memory that is kept
    const auto &ram = ((HostMemory::Block *)h.service.pages(k.handle, Mine)->object)->ram;
    const auto reach = [&] {
        const uint8_t *to = (uint8_t *)h.soft.translate(0, k.va, false);
        return to && to >= ram.data() && to < ram.data() + ram.size();
    };
    CHECK(!reach());
    h.soft.tlb.clear();
    CHECK(!reach());
    CHECK(h.service.submit(render(k, true), Mine, number) == Result::Offline && h.service.destroy(k.handle, Mine) == Result::Ok);
    CHECK(h.service.lost() == 1 && h.memory.live_bytes == bytes + 16384);
}
} // namespace

int main() {
    owners();
    released_under_a_job();
    full_queue();
    dies_in_submit();
    CHECK(h.service.buffers() == 0 && h.memory.live_bytes == 0, "%u buffers, %llu bytes left", h.service.buffers(), h.memory.live_bytes);
    flush_waits();
    never_resets();
    puts(errors ? "service: FAILED" : "service: as expected");
    return errors != 0;
}
