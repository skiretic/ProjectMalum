// SPDX-License-Identifier: MIT
// Hardware facts, where shader code may lie, from: Linux's panfrost_gem.c and panfrost_mmu.c (GPL-2.0). No code taken.
#include "g77_service.hpp"

namespace g77 {
namespace {
constexpr u32 PageSize = 4096;
// Buffers live below 4 GiB: the records carry 32-bit addresses. Shader code must not touch a 4 GiB
// boundary nor cross a 16 MiB one, so no buffer below 16 MiB does.
constexpr u64 First = 0x02000000, End = 0xfe000000, CodeSpan = 0x01000000;
} // namespace

bool Service::start() {
    GpuLock l(platform_);
    return !gpu_.dead();
}
void Service::stop() {
    for (u32 i = 0; i < Buffers; i++)
        if (buffers_[i].live) remove(i);
    for (Space &s : spaces_)
        if (s.live) s.leaving = true, drop(s);
}
bool Service::flush(const Space &s, u64 va, u64 bytes, bool new_only) {
    if (s.as == None) return true; // leave() has flushed all of it
    // Usually done at once. If not, the interrupt handlers must get at the GPU meanwhile, and no other core may spin for
    // the lock that long.
    for (u32 ms = 0;; ms++) {
        {
            GpuLock l(platform_);
            if (!ms) gpu_.flush_start(s.as, va, bytes, new_only);
            constexpr u32 patience = Gpu::FlushPatience / 1000;
            if (ms && ms % patience == 0) gpu_.flush_late(ms > patience);
            if (const Gpu::Flush f = gpu_.flush_run(50); f != Gpu::Flush::Waits) return f == Gpu::Flush::Done;
        }
        platform_.sleep_ms();
    }
}

// ---- address spaces ------------------------------------------------------------------------------------
void Service::desktop(u64 owner) {
    for (u64 &d : desktops_)
        if (!d) {
            d = owner;
            return;
        }
}
bool Service::is_desktop(u64 owner) const {
    for (const u64 d : desktops_)
        if (d == owner) return true;
    return false;
}
bool Service::spoiled(u64 owner) {
    if (!spoil_ || owner == spared_ || !is_desktop(owner)) return false;
    spoil_--;
    return true;
}
Service::Space *Service::space(u64 owner, bool create) {
    Space *empty = nullptr;
    if (create)
        for (Space &s : spaces_)
            drop(s);
    for (Space &s : spaces_) {
        if (s.live && !s.leaving && s.owner == owner) return &s;
        if (!s.live && !empty) empty = &s;
    }
    const bool desktop = is_desktop(owner);
    if (!create || !empty || (!desktop && live_spaces_ + Desktops >= Spaces)) return nullptr;
    *empty = {};
    empty->owner = owner;
    empty->as = None;
    empty->desktop = desktop;
    if (!empty->table.init(desktop ? static_cast<TableMemory &>(platform_) : tables_)) return nullptr;
    empty->live = true;
    live_spaces_++;
    return empty;
}
bool Service::leave(Space &s) {
    if (s.as == None) return true;
    if (!flush(s, 0, 1ull << 48)) return false;
    GpuLock l(platform_);
    if (!gpu_.assign(s.as, 0)) return false;
    in_[s.as] = nullptr;
    s.as = None;
    return true;
}
bool Service::enter(Space &s) {
    if (s.as != None) return true;
    u32 present;
    {
        GpuLock l(platform_);
        present = gpu_.info().as_present;
    }
    // 0 is the desktop's; its further clients take what everybody takes.
    u32 as = s.desktop && !in_[0] ? 0 : None;
    for (u32 i = 1; i < Hardware && as == None; i++)
        if (present >> i & 1 && !in_[i]) as = i;
    if (as == None) {
        Space *idle = nullptr;
        for (u32 i = 1; i < Hardware; i++)
            if (in_[i] && !in_[i]->jobs && (!idle || in_[i]->used < idle->used)) idle = in_[i];
        if (!idle) return false;
        as = idle->as;
        if (!leave(*idle)) return false;
        moves_++;
    }
    GpuLock l(platform_);
    if (!gpu_.assign(as, s.table.root())) return false;
    faults_[as].seen = false;
    in_[as] = &s;
    s.as = as;
    return true;
}
void Service::drop(Space &s) {
    if (!s.live || !s.leaving || s.buffers || s.jobs) return;
    if (!leave(s)) return; // the GPU may still walk the table; space() tries again
    s.table.destroy();
    s.live = false;
    live_spaces_--;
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
u32 Service::place(u32 space, u64 bytes) const {
    const auto fit = [&](u64 at) {
        if (bytes <= CodeSpan && (at / CodeSpan) != (at + bytes - 1) / CodeSpan)
            at = (at / CodeSpan + 1) * CodeSpan;
        return at;
    };
    u64 at = fit(First);
    for (u32 i = 0; i < live_; i++) {
        const Buffer &b = buffers_[order_[i]];
        if (b.space != space) continue;
        if (at + bytes + guard <= b.va) return (u32)at;
        at = fit(b.va + b.pages.bytes + guard);
    }
    return at + bytes <= End ? (u32)at : 0;
}

Result Service::insert(const Pages &pages, Space &s, bool adopted, u32 &handle, u32 &va, u64 kind) {
    if (!s.desktop &&
        foreign_buffers_ >= Buffers - DesktopBuffers - (s.buffers >= OthersBuffers ? OthersBuffers : 0))
        return Result::NoMemory;
    const u32 number = (u32)(&s - spaces_);
    u32 index = 0;
    while (index < Buffers && buffers_[index].live)
        index++;
    va = index < Buffers ? place(number, pages.bytes) : 0;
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
        if (!pa || !run || !s.table.map(va + done, pa, run, MapWrite | MapExecute)) {
            s.table.unmap(va, done);
            if (flush(s, va, pages.bytes)) return Result::NoMemory;
            lost_++;
            return Result::Offline;
        }
        done += run;
    }
    // The GPU may hold the empty entries that were there before.
    if (!stuck && !flush(s, va, pages.bytes, true)) {
        s.table.unmap(va, pages.bytes);
        lost_++;
        return Result::Offline;
    }
    buffers_[index] = {pages, s.owner, va, 0, number, 0, 0, true, false, adopted, !stuck, kind};
    s.buffers++;
    foreign_buffers_ += !s.desktop;
    u32 at = live_++;
    const auto after = [&](const Buffer &b) { return b.space != number ? b.space > number : b.va > va; };
    for (; at && after(buffers_[order_[at - 1]]); at--)
        order_[at] = order_[at - 1];
    order_[at] = (u16)index;
    handle = index + 1;
    return Result::Ok;
}
Result Service::create(u64 bytes, u64 owner, u32 &handle, u32 &va, u64 kind) {
    if (!bytes || bytes > End - First) return Result::BadArgument;
    Space *s = space(owner, true);
    if (!s) return Result::NoMemory;
    Pages p;
    if (!platform_.allocate((bytes + PageSize - 1) & ~(u64)(PageSize - 1), p)) return Result::NoMemory;
    const Result r = insert(p, *s, false, handle, va, kind);
    if (r != Result::Ok && r != Result::Offline) platform_.release(p);
    return r;
}
Result Service::adopt(const Pages &pages, u64 owner, u32 &handle, u32 &va) {
    if (!pages.bytes || pages.bytes % PageSize) return Result::BadArgument;
    Space *s = space(owner, true);
    return s ? insert(pages, *s, true, handle, va, malum_buffer_kind("surface")) : Result::NoMemory;
}
void Service::remove(u32 index) {
    Buffer &b = buffers_[index];
    Space &s = spaces_[b.space];
    // Others may read the surface later, and what is known of its writer goes with this buffer.
    if (b.written) platform_.clean_invalidate(b.pages, 0, b.pages.bytes);
    if (b.mapped) s.table.unmap(b.va, b.pages.bytes);
    // before the pages belong to somebody else
    if (!b.mapped || flush(s, b.va, b.pages.bytes))
        platform_.release(b.pages);
    else
        lost_++;
    gone_[gone_next_++ % 256] = {b.owner, b.va, b.pages.bytes, submitted_};
    u32 at = 0;
    while (at < live_ && order_[at] != index)
        at++;
    for (live_--; at < live_; at++)
        order_[at] = order_[at + 1];
    b = {};
    s.buffers--;
    foreign_buffers_ -= !s.desktop;
    drop(s);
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
    if (Space *s = space(owner, false)) {
        s->leaving = true;
        drop(*s); // or when its last job has ended
    }
    for (u64 &d : desktops_)
        if (d == owner) d = 0;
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
    if (count > MALUM_JOB_BUFFERS_LONG ||
        flags & ~(u32)(MALUM_JOB_CACHE_SYNC | MALUM_JOB_MARKS_READS | MALUM_JOB_MARKS_CLEAN))
        return Result::BadArgument;
    if (submitted_ - completed_ >= Depth) return Result::Busy;
    Space *const s = space(owner, false);
    if (!s) return Result::NotFound; // it has no buffer, so no job either
    if (!s->desktop) {
        if (s->failures >= OwnerFailures) return Result::Offline;
        if (s->jobs >= OwnerDepth || foreign_jobs_ >= Depth - DesktopDepth) return Result::Busy;
    }
    const u32 marked = marks(flags);
    for (u32 i = 0; i < count; i++)
        if (!find(handles[i] & ~marked, owner)) return Result::NotFound;
    if (!enter(*s)) return Result::Busy;
    s->jobs++;
    cleaned_.jobs++;
    s->used = submitted_ + 1;
    foreign_jobs_ += !s->desktop;
    w = &work_[(submitted_ + 1) % Depth];
    *w = {.number = submitted_ + 1,
          .count = count,
          .handles = {},
          .left = 0,
          .space = (u32)(s - spaces_),
          .as = s->as,
          .status = Done,
          .sync = (flags & MALUM_JOB_CACHE_SYNC) != 0,
          .marks = marked,
          .draws = false,
          .shows = false};
    for (u32 i = 0; i < count; i++) {
        w->handles[i] = handles[i];
        Buffer &b = buffers_[(handles[i] & ~marked) - 1];
        b.uses++;
        if (!w->sync || !b.pages.cpu_mapped) continue;
        if (handles[i] & marked & MALUM_JOB_CLEAN) {
            cleaned_.spared += b.pages.bytes;
            continue;
        }
        cleaned_.before += b.pages.bytes;
        platform_.clean_invalidate(b.pages, 0, b.pages.bytes);
    }
    return Result::Ok;
}

static constexpr u64 Nowhere = 0x5a0000000000ull; // all buffers are below 4 GiB

Result Service::submit(const MalumQueuedCl &q, u64 owner, u64 &number) {
    if (q.bo_count > MALUM_JOB_BUFFERS) return Result::BadArgument;
    return render(q.cl, q.bo_handles, q.bo_count, q.flags, owner, number);
}
Result Service::submit(const MalumQueuedClLong &q, u64 owner, u64 &number) {
    return render(q.cl, q.bo_handles, q.bo_count, q.flags, owner, number);
}
Result Service::render(const MalumClJob &cl, const u32 *handles, u32 count, u32 flags, u64 owner,
                       u64 &number) {
    if (!cl.rcl_start || (cl.bcl_start | cl.rcl_start) & 127) return Result::BadArgument;
    const bool draws = cl.bcl_end > cl.bcl_start;
    // both hardware queues must take it: half a job is worse than none
    {
        GpuLock l(platform_); // nobody else submits, so what is free now stays free
        if (gpu_.queued(Vertex) == Gpu::Queue || gpu_.queued(Fragment) == Gpu::Queue) return Result::Busy;
    }
    Work *w;
    if (const Result r = begin(handles, count, flags, owner, w); r != Result::Ok) return r;
    number = ++submitted_;
    will_use(*w, 0);
    w->draws = true;
    const bool spoil = spoiled(owner);
    GpuLock l(platform_);
    const bool brief = !spaces_[w->space].desktop;
    // Set first: a job can end inside of submit(), when the one it waits for has failed.
    w->left = draws ? 2 : 1;
    // A GPU that has died since then takes nothing: the work is over, and has failed.
    u32 vertex = 0;
    const u32 before = gpu_.order() & VertexWaits ? last_[Fragment] : 0;
    if (draws && !(vertex = gpu_.submit(Vertex, {.chain = spoil ? Nowhere : cl.bcl_start,
                                                 .as = (uint8_t)w->as,
                                                 .after_slot = Fragment,
                                                 .after = before,
                                                 .only_order = true,
                                                 .brief = brief,
                                                 .cookie = w}))) {
        job_finished(Vertex, 0, w, Terminated);
        job_finished(Fragment, 0, w, Terminated);
    } else {
        if (vertex) last_[Vertex] = vertex;
        // Without draws it still comes after the kernels that were sent before.
        const u32 fragment = gpu_.submit(Fragment, {.chain = spoil ? Nowhere : cl.rcl_start,
                                                    .as = (uint8_t)w->as,
                                                    .after_slot = Vertex,
                                                    .after = last_[Vertex],
                                                    .only_order = !vertex,
                                                    .brief = brief,
                                                    .cookie = w});
        if (fragment)
            last_[Fragment] = fragment;
        else
            job_finished(Fragment, 0, w, Terminated);
    }
    return Result::Ok;
}
Result Service::submit(const MalumQueuedCsd &q, u64 owner, u64 &number, u32 picture) {
    if (!q.csd.cfg[0] || q.csd.cfg[0] & 127 || q.bo_count > MALUM_JOB_BUFFERS) return Result::BadArgument;
    {
        GpuLock l(platform_);
        if (gpu_.queued(Vertex) == Gpu::Queue) return Result::Busy;
    }
    Work *w;
    if (const Result r = begin(q.bo_handles, q.bo_count, 0, owner, w); r != Result::Ok) return r;
    number = ++submitted_;
    will_use(*w, picture);
    w->shows = picture && find(picture, owner);
    pictures_ += w->shows;
    const bool spoil = spoiled(owner);
    GpuLock l(platform_);
    w->left = 1;
    // A kernel may read what was drawn before.
    const u32 kernel = gpu_.submit(Vertex, {.chain = spoil ? Nowhere : q.csd.cfg[0],
                                            .as = (uint8_t)w->as,
                                            .after_slot = Fragment,
                                            .after = last_[Fragment],
                                            .only_order = true,
                                            .brief = !spaces_[w->space].desktop,
                                            .cookie = w});
    if (kernel)
        last_[Vertex] = kernel;
    else
        job_finished(Vertex, 0, w, Terminated);
    return Result::Ok;
}

void Service::mmu_fault(unsigned as, u32 status, u64 address) {
    faults_[as % Hardware] = {address, true, status};
}
void Service::job_finished(Slot slot, u32, void *cookie, u32 status) {
    Work &w = *static_cast<Work *>(cookie);
    if (status != Done && w.status == Done) {
        w.status = status;
        auto &seen = faults_[w.as % Hardware];
        const bool fault = seen.seen;
        failures_[failure_next_++ % 8] = {w.number,
                                          (u32)(slot == Vertex
                                                    ? fault ? MALUM_FAIL_BCL_MMU : MALUM_FAIL_BCL_TIMEOUT
                                                : fault ? MALUM_FAIL_RCL_MMU
                                                        : MALUM_FAIL_RCL_TIMEOUT),
                                          status,
                                          seen.address,
                                          fault,
                                          0,
                                          0,
                                          0,
                                          false,
                                          false,
                                          0,
                                          0,
                                          0,
                                          0,
                                          fault ? seen.status >> 8 & 3 : 0};
        seen.seen = false;
    }
    ended_ |= !--w.left;
    // Once for each picture, and at most Depth jobs. An entry that has been used again has another number.
    for (u64 n = completed_ + 1; w.shows && n < w.number; n++) {
        const Work &before = work_[n % Depth];
        early_ += before.number == n && before.draws && before.left;
    }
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
void Service::explain(const Work &w) {
    Failure f;
    if (!failure(w.number, f)) return;
    f.owner = spaces_[w.space].owner;
    f.desktop = spaces_[w.space].desktop;
    u32 near = 0; // its handle
    for (u32 i = 0; i < live_ && f.has_address; i++) {
        const Buffer &b = buffers_[order_[i]];
        if (b.space == w.space && b.va <= f.address)
            near = order_[i] + 1u, f.near_va = b.va, f.near_bytes = b.pages.bytes, f.near_kind = b.kind;
    }
    for (u32 k = 0; k < w.count; k++)
        f.near_named |= near && (w.handles[k] & ~w.marks) == near;
    Gone old;
    for (u32 n = 0; f.has_address && gone(f.owner, n, old); n++)
        if (f.address >= old.va && f.address - old.va < old.bytes) {
            f.gone_va = old.va, f.gone_bytes = old.bytes, f.gone_jobs = submitted_ - old.job;
            break;
        }
    GpuLock l(platform_);
    for (Failure &x : failures_)
        if (x.number == w.number) x = f;
}
bool Service::gone(u64 owner, u32 n, Gone &out) const {
    for (u32 i = 1; i <= 256; i++) {
        const Gone &o = gone_[(gone_next_ - i) % 256];
        if (!o.bytes || o.owner != owner || n--) continue;
        out = o;
        return true;
    }
    return false;
}
u64 Service::hand_over(const void *surface) {
    shown_[++handed_ % 8] = {surface, submitted_, ~0ull};
    return handed_;
}
void Service::let_go(u64 number) {
    if (number && number <= handed_ && handed_ - number < 8) shown_[number % 8].to = submitted_;
}
void Service::drawn_late(const Work &w) {
    const auto writes = [&](const void *surface) {
        for (u32 i = 0; surface && i < w.count; i++)
            if (!(w.handles[i] & w.marks & MALUM_JOB_READS) &&
                buffers_[(w.handles[i] & ~w.marks) - 1].pages.surface == surface)
                return true;
        return false;
    };
    const Shown *newest = nullptr; // before this job
    for (u64 n = handed_; n && handed_ - n < 8; n--) {
        const Shown &s = shown_[n % 8];
        if (s.from >= w.number) continue;
        if (!newest) newest = &s;
        if (w.number <= s.to && writes(s.surface)) {
            late_++;
            return;
        }
    }
    again_ += newest && writes(newest->surface);
}
// picture: the one that a panel job shows. It has no marks, but only reads that.
void Service::will_use(const Work &w, u32 picture) {
    if (!spaces_[w.space].lock) return;
    for (u32 i = 0; i < w.count; i++) {
        const u32 handle = w.handles[i] & ~w.marks;
        Buffer &b = buffers_[handle - 1];
        if (!b.pages.surface) continue;
        b.used = w.number;
        if (!(w.handles[i] & w.marks & MALUM_JOB_READS) && handle != picture) b.written = w.number;
    }
}
Result Service::relies_on_lock(u64 owner) {
    Space *s = space(owner, true);
    if (!s) return Result::NoMemory;
    s->lock = true;
    return Result::Ok;
}
u64 Service::newest(const void *surface, u64 Buffer::*which) const {
    u64 job = 0;
    for (u32 i = 0; surface && i < live_; i++) {
        const Buffer &b = buffers_[order_[i]];
        if (b.pages.surface == surface && b.*which > job) job = b.*which;
    }
    return job;
}
u64 Service::writer(const void *surface) const {
    return newest(surface, &Buffer::written);
}
u64 Service::user(const void *surface) const {
    return newest(surface, &Buffer::used);
}
void Service::to_cpu(const void *surface) {
    bool forgotten = false;
    for (u32 i = 0; surface && i < live_; i++) {
        Buffer &b = buffers_[order_[i]];
        if (b.pages.surface != surface || !b.written) continue;
        // the same memory for all who have it
        if (!forgotten) platform_.clean_invalidate(b.pages, 0, b.pages.bytes);
        forgotten = true;
        if (b.written <= completed_) b.written = 0; // a newer job may still write
    }
}
Service::Order Service::order() const {
    GpuLock l(platform_);
    return {pictures_, early_, late_, again_};
}
void Service::finish(Work &w) {
    if (w.draws) drawn_late(w);
    completed_++;
    uint8_t &bits = ended_badly_[w.number % Remembered / 8];
    const uint8_t bit = 1u << w.number % 8;
    bits = w.status != Done ? bits | bit : bits & ~bit;
    if (w.status != Done) {
        failed_last_ = w.number;
        failed_++;
    }
    Space &s = spaces_[w.space];
    if (w.status != Done) explain(w);
    if (w.status != Done && w.status != Lost) {
        s.failures++;
        desktop_failed_ += s.desktop;
    }
    for (u32 i = 0; i < w.count; i++) {
        const u32 handle = w.handles[i] & ~w.marks;
        Buffer &b = buffers_[handle - 1];
        // The CPU may have read lines ahead while the GPU wrote: they go before anybody looks.
        if (w.sync && b.pages.cpu_mapped && !(w.handles[i] & w.marks)) {
            cleaned_.after += b.pages.bytes;
            platform_.clean_invalidate(b.pages, 0, b.pages.bytes);
        }
        if (!--b.uses && b.dying) remove(handle - 1);
    }
    s.jobs--;
    foreign_jobs_ -= !s.desktop;
    drop(s);
}
Service::Status Service::status(u64 number) const {
    Failure ignored;
    // More jobs than failures_ has room for can fail at once, when the GPU is given up: whoever asks for the first of them must
    // not hear that it went well.
    const bool ended = number && number <= completed_ && completed_ - number < Remembered;
    return {submitted_, completed_, failed_last_, number <= completed_,
            ended ? (ended_badly_[number % Remembered / 8] >> number % 8 & 1) != 0
                  : failure(number, ignored)};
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
