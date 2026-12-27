#include "g77_service.hpp"

namespace g77 {
namespace {
constexpr u32 PageSize = 4096;
// Buffers live below 4 GiB: the records carry 32-bit addresses. Shader code must not touch a 4 GiB
// boundary nor cross a 16 MiB one, so no buffer below 16 MiB does.
constexpr u64 First = 0x02000000, End = 0xfe000000, CodeSpan = 0x01000000;
// An unmapped page between buffers: a shader that runs past the end faults instead of reading the next one.
constexpr u32 Guard = PageSize;
} // namespace

bool Service::start() {
    if (!table_.init(platform_)) return false;
    GpuLock l(platform_);
    return gpu_.bind(0, table_);
}
void Service::stop() {
    {
        GpuLock l(platform_);
        gpu_.unbind(0);
    }
    for (u32 i = 0; i < Buffers; i++)
        if (buffers_[i].live) remove(i);
    if (!gpu_.stuck()) table_.destroy();
}
bool Service::flush(u64 va, u64 bytes, bool new_only) {
    // Usually done at once. If not, the interrupt handlers must get at the GPU meanwhile, and no other core may spin for
    // the lock that long.
    for (u32 ms = 0;; ms++) {
        {
            GpuLock l(platform_);
            if (!ms) gpu_.flush_start(0, va, bytes, new_only);
            constexpr u32 patience = Gpu::FlushPatience / 1000;
            if (ms && ms % patience == 0) gpu_.flush_late(ms > patience);
            if (const Gpu::Flush f = gpu_.flush_run(50); f != Gpu::Flush::Waits) return f == Gpu::Flush::Done;
        }
        platform_.sleep_ms();
    }
}

// ---- buffers -------------------------------------------------------------------------------------------
Service::Buffer *Service::find(u32 handle, u64 owner) {
    if (!handle || handle > Buffers) return nullptr;
    Buffer &b = buffers_[handle - 1];
    return b.live && !b.dying && b.owner == owner ? &b : nullptr;
}
Pages *Service::pages(u32 handle, u64 owner) {
    Buffer *b = find(handle, owner);
    return b ? &b->pages : nullptr;
}

// the first gap that fits, in address order
u32 Service::place(u64 bytes) const {
    const auto fit = [&](u64 at) {
        if (bytes <= CodeSpan && (at / CodeSpan) != (at + bytes - 1) / CodeSpan)
            at = (at / CodeSpan + 1) * CodeSpan;
        return at;
    };
    u64 at = fit(First);
    for (u32 i = 0; i < live_; i++) {
        const Buffer &b = buffers_[order_[i]];
        if (at + bytes + Guard <= b.va) return (u32)at;
        at = fit(b.va + b.pages.bytes + Guard);
    }
    return at + bytes <= End ? (u32)at : 0;
}

Result Service::insert(const Pages &pages, u64 owner, bool adopted, u32 &handle, u32 &va) {
    u32 index = 0;
    while (index < Buffers && buffers_[index].live)
        index++;
    va = index < Buffers ? place(pages.bytes) : 0;
    if (!va) return Result::NoMemory;
    bool stuck;
    {
        GpuLock l(platform_);
        stuck = gpu_.stuck();
    }
    // A GPU that did not reset gets nothing more to reach. The CPU can use the buffer all the same.
    for (u64 done = 0; done < pages.bytes && !stuck;) {
        u64 run = 0;
        const u64 pa = platform_.segment(pages, done, &run);
        if (run > pages.bytes - done) run = pages.bytes - done;
        // Everything may hold shader code: the request to create a buffer does not say what it is for.
        if (!pa || !run || !table_.map(va + done, pa, run, MapWrite | MapExecute)) {
            table_.unmap(va, done);
            if (flush(va, pages.bytes)) return Result::NoMemory;
            lost_++;
            return Result::Offline;
        }
        done += run;
    }
    // The GPU may hold the empty entries that were there before.
    if (!stuck && !flush(va, pages.bytes, true)) {
        table_.unmap(va, pages.bytes);
        lost_++;
        return Result::Offline;
    }
    buffers_[index] = {pages, owner, va, 0, true, false, adopted, !stuck};
    u32 at = live_++;
    for (; at && buffers_[order_[at - 1]].va > va; at--)
        order_[at] = order_[at - 1];
    order_[at] = (u16)index;
    handle = index + 1;
    return Result::Ok;
}
Result Service::create(u64 bytes, u64 owner, u32 &handle, u32 &va) {
    if (!bytes || bytes > End - First) return Result::BadArgument;
    Pages p;
    if (!platform_.allocate((bytes + PageSize - 1) & ~(u64)(PageSize - 1), p)) return Result::NoMemory;
    const Result r = insert(p, owner, false, handle, va);
    if (r != Result::Ok && r != Result::Offline) platform_.release(p);
    return r;
}
Result Service::adopt(const Pages &pages, u64 owner, u32 &handle, u32 &va) {
    if (!pages.bytes || pages.bytes % PageSize) return Result::BadArgument;
    return insert(pages, owner, true, handle, va);
}
void Service::remove(u32 index) {
    Buffer &b = buffers_[index];
    if (b.mapped) table_.unmap(b.va, b.pages.bytes);
    // before the pages belong to somebody else
    if (!b.mapped || flush(b.va, b.pages.bytes)) platform_.release(b.pages);
    else lost_++;
    u32 at = 0;
    while (at < live_ && order_[at] != index)
        at++;
    for (live_--; at < live_; at++)
        order_[at] = order_[at + 1];
    b = {};
}
Result Service::destroy(u32 handle, u64 owner) {
    Buffer *b = find(handle, owner);
    if (!b) return Result::NotFound;
    if (b->uses)
        b->dying = true; // the last job that names it removes it
    else
        remove(handle - 1);
    return Result::Ok;
}
void Service::owner_gone(u64 owner) {
    for (u32 i = 0; i < Buffers; i++)
        if (buffers_[i].live && !buffers_[i].dying && buffers_[i].owner == owner) destroy(i + 1, owner);
}
Result Service::sync(u32 handle, u64 owner, u64 va, u64 bytes) {
    Buffer *b = find(handle, owner);
    if (!b) return Result::NotFound;
    u64 first = 0, count = b->pages.bytes;
    if (bytes && !malum_sync_range(b->va, b->pages.bytes, va, bytes, &first, &count))
        return Result::BadArgument;
    platform_.clean_invalidate(b->pages, first, count);
    return Result::Ok;
}

// ---- jobs ----------------------------------------------------------------------------------------------
Result Service::begin(const u32 *handles, u32 count, u32 flags, u64 owner, Work *&w) {
    {
        GpuLock l(platform_);
        if (gpu_.dead()) return Result::Offline;
    }
    if (count > MALUM_JOB_BUFFERS || flags & ~(u32)(MALUM_JOB_CACHE_SYNC | MALUM_JOB_MARKS_READS))
        return Result::BadArgument;
    if (submitted_ - completed_ >= Depth) return Result::Busy;
    const bool marks = flags & MALUM_JOB_MARKS_READS;
    for (u32 i = 0; i < count; i++)
        if (!find(marks ? handles[i] & ~MALUM_JOB_READS : handles[i], owner)) return Result::NotFound;
    w = &work_[(submitted_ + 1) % Depth];
    *w = {.number = submitted_ + 1,
          .count = count,
          .handles = {},
          .left = 0,
          .status = Done,
          .sync = (flags & MALUM_JOB_CACHE_SYNC) != 0,
          .marks_reads = marks};
    for (u32 i = 0; i < count; i++) {
        w->handles[i] = handles[i];
        Buffer &b = buffers_[(marks ? handles[i] & ~MALUM_JOB_READS : handles[i]) - 1];
        b.uses++;
        if (w->sync && b.pages.cpu_mapped) platform_.clean_invalidate(b.pages, 0, b.pages.bytes);
    }
    return Result::Ok;
}

Result Service::submit(const MalumQueuedCl &q, u64 owner, u64 &number) {
    if (!q.cl.rcl_start || (q.cl.bcl_start | q.cl.rcl_start) & 127) return Result::BadArgument;
    const bool draws = q.cl.bcl_end > q.cl.bcl_start;
    // both hardware queues must take it: half a job is worse than none
    {
        GpuLock l(platform_); // nobody else submits, so what is free now stays free
        if (gpu_.queued(Vertex) == Gpu::Queue || gpu_.queued(Fragment) == Gpu::Queue) return Result::Busy;
    }
    Work *w;
    if (const Result r = begin(q.bo_handles, q.bo_count, q.flags, owner, w); r != Result::Ok) return r;
    number = ++submitted_;
    GpuLock l(platform_);
    // Set first: a job can end inside of submit(), when the one it waits for has failed.
    w->left = draws ? 2 : 1;
    // A GPU that has died since then takes nothing: the work is over, and has failed.
    u32 vertex = 0;
    if (draws && !(vertex = gpu_.submit(Vertex, {.chain = q.cl.bcl_start, .cookie = w}))) {
        job_finished(Vertex, 0, w, Terminated);
        job_finished(Fragment, 0, w, Terminated);
    } else {
        if (vertex) last_[Vertex] = vertex;
        // Without draws it still comes after the kernels that were sent before.
        const u32 fragment = gpu_.submit(Fragment, {.chain = q.cl.rcl_start,
                                                    .after_slot = Vertex,
                                                    .after = last_[Vertex],
                                                    .only_order = !vertex,
                                                    .cookie = w});
        if (fragment) last_[Fragment] = fragment;
        else job_finished(Fragment, 0, w, Terminated);
    }
    return Result::Ok;
}
Result Service::submit(const MalumQueuedCsd &q, u64 owner, u64 &number) {
    if (!q.csd.cfg[0] || q.csd.cfg[0] & 127) return Result::BadArgument;
    {
        GpuLock l(platform_);
        if (gpu_.queued(Vertex) == Gpu::Queue) return Result::Busy;
    }
    Work *w;
    if (const Result r = begin(q.bo_handles, q.bo_count, 0, owner, w); r != Result::Ok) return r;
    number = ++submitted_;
    GpuLock l(platform_);
    w->left = 1;
    // A kernel may read what was drawn before.
    const u32 kernel = gpu_.submit(Vertex, {.chain = q.csd.cfg[0], .after_slot = Fragment, .after = last_[Fragment],
                                            .only_order = true, .cookie = w});
    if (kernel) last_[Vertex] = kernel;
    else job_finished(Vertex, 0, w, Terminated);
    return Result::Ok;
}

void Service::mmu_fault(unsigned, u32, u64 address) {
    fault_address_ = address;
    fault_seen_ = true;
}
void Service::job_finished(Slot slot, u32, void *cookie, u32 status) {
    Work &w = *static_cast<Work *>(cookie);
    if (status != Done && w.status == Done) {
        w.status = status;
        const bool fault = fault_seen_;
        failures_[failure_next_++ % 8] = {w.number,
                                          (u32)(slot == Vertex
                                                    ? fault ? MALUM_FAIL_BCL_MMU : MALUM_FAIL_BCL_TIMEOUT
                                                : fault ? MALUM_FAIL_RCL_MMU
                                                        : MALUM_FAIL_RCL_TIMEOUT),
                                          status, fault_address_, fault};
        fault_seen_ = false;
    }
    w.left--;
}
bool Service::work_to_collect() const {
    if (completed_ == submitted_) return false;
    GpuLock l(platform_);
    return !work_[(completed_ + 1) % Depth].left;
}
// The two slots end jobs in their own order; the numbers are given back in order.
void Service::collect() {
    while (work_to_collect())
        finish(work_[(completed_ + 1) % Depth]);
}
void Service::finish(Work &w) {
    completed_++;
    if (w.status != Done) {
        failed_last_ = w.number;
        failed_++;
    }
    for (u32 i = 0; i < w.count; i++) {
        const u32 handle = w.marks_reads ? w.handles[i] & ~MALUM_JOB_READS : w.handles[i];
        Buffer &b = buffers_[handle - 1];
        // The CPU may have read lines ahead while the GPU wrote: they go before anybody looks.
        if (w.sync && b.pages.cpu_mapped && !(w.marks_reads && w.handles[i] & MALUM_JOB_READS))
            platform_.clean_invalidate(b.pages, 0, b.pages.bytes);
        if (!--b.uses && b.dying) remove(handle - 1);
    }
}
Service::Status Service::status(u64 number) const {
    Failure ignored;
    return {submitted_, completed_, failed_last_, number <= completed_, failure(number, ignored)};
}
bool Service::failure(u64 number, Failure &out) const {
    GpuLock l(platform_);
    for (const Failure &f : failures_)
        if (number && f.number == number) {
            out = f;
            return true;
        }
    return false;
}
} // namespace g77
