// SPDX-License-Identifier: MIT
// Buffers and the job queue (drivers/experimental/mali-g77/g77_service.cpp) at their edges, on the software GPU: clients that touch what is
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
    MalumQueuedCsd c = {.csd = {.cfg = {0x1000}}, .bo_count = MALUM_JOB_BUFFERS + 1};
    CHECK(h.service.submit(c, Mine, number) == Result::BadArgument);
    CHECK(h.service.destroy(j.handle, Mine) == Result::Ok);
}

// More buffers than a short request has room for: all of them stay until the job has ended.
void long_job() {
    const Job j = null_jobs(2);
    static MalumQueuedClLong q_long;
    q_long = {.cl = render(j, true).cl, .bo_count = MALUM_JOB_BUFFERS_LONG};
    u64 number = 0;
    u32 va = 0;
    q_long.bo_handles[0] = j.handle;
    for (u32 i = 1; i < MALUM_JOB_BUFFERS_LONG; i++)
        CHECK(h.service.create(4096, Mine, q_long.bo_handles[i], va) == Result::Ok);
    const u32 last = q_long.bo_handles[MALUM_JOB_BUFFERS_LONG - 1], before = h.service.buffers();
    q_long.bo_count++;
    CHECK(h.service.submit(q_long, Mine, number) == Result::BadArgument);
    q_long.bo_count--;
    q_long.bo_handles[300] ^= 0x100000;
    CHECK(h.service.submit(q_long, Mine, number) == Result::NotFound);
    q_long.bo_handles[300] ^= 0x100000;
    CHECK(h.service.submit(q_long, Mine, number) == Result::Ok);
    CHECK(h.service.destroy(last, Mine) == Result::Ok && h.service.buffers() == before);
    h.progress(true);
    CHECK(h.service.buffers() == before - 1);
    for (u32 i = 0; i + 1 < MALUM_JOB_BUFFERS_LONG; i++)
        CHECK(h.service.destroy(q_long.bo_handles[i], Mine) == Result::Ok);
}

// malum_gpu_order=2: the vertex job of a pass waits for the pixel job of the one before.
void vertex_waits() {
    for (u32 order : {0u, (u32)VertexWaits}) {
        const Job a = null_jobs(2), b = null_jobs(2);
        u64 first = 0, second = 0;
        h.gpu.set_order(order);
        CHECK(h.service.submit(render(a, true), Mine, first) == Result::Ok && h.service.submit(render(b, true), Mine, second) == Result::Ok);
        const auto interrupt = [] {
            h.memory.lock_gpu();
            h.gpu.job_interrupt();
            h.memory.unlock_gpu();
        };
        while (h.soft.step(Vertex)) {}
        interrupt();
        CHECK(h.gpu.queued(Vertex) == (order ? 1 : 0) && h.gpu.active(Vertex) == false && h.gpu.queued(Fragment) == 2);
        while (h.soft.step(Fragment)) {}
        interrupt();
        CHECK(h.gpu.active(Vertex) == (order != 0));
        h.progress(true);
        CHECK(h.service.status(second).done && !h.service.status(first).failed && !h.service.status(second).failed);
        CHECK(h.service.destroy(a.handle, Mine) == Result::Ok && h.service.destroy(b.handle, Mine) == Result::Ok);
    }
    h.gpu.set_order(0);
}

void released_under_a_job() {
    const u32 before = h.service.buffers();
    const Job j = null_jobs(2);
    u64 number = 0;
    CHECK(h.service.submit(render(j, true), Mine, number) == Result::Ok && !h.service.status(number).done);
    CHECK(h.service.destroy(j.handle, Mine) == Result::Ok && !h.service.pages(j.handle, Mine));
    CHECK(h.service.buffers() == before + 1); // the job still uses it
    const auto ended = [] {
        h.memory.lock_gpu();
        const bool any = h.service.ended();
        h.memory.unlock_gpu();
        return any;
    };
    (void)ended();
    // The interrupts of its halves, one by one: the worker is told when there is something to collect, and only then.
    for (unsigned i = 0; !h.service.work_to_collect() && i < 100; i++) {
        CHECK(!ended());
        h.soft.step(i % 2);
        h.memory.lock_gpu();
        h.gpu.job_interrupt();
        h.memory.unlock_gpu();
    }
    CHECK(h.service.work_to_collect() && ended() && !ended());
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
        CHECK(h.service.given_up());
        CHECK(h.service.submit(render(j, true), Mine, number) == Result::Offline);
        CHECK(h.service.destroy(j.handle, Mine) == Result::Ok);
        h.memory.lock_gpu();
        CHECK(h.gpu.start() == Gpu::Error::Halted);
        h.gpu.allow_start();
        CHECK(h.gpu.start() == Gpu::Error::None);
        h.memory.unlock_gpu();
        CHECK(!h.service.given_up());
    }
    released_under_a_job(); // and it works again
}

// ---- address spaces: every owner for itself ----

uint8_t *cpu(u32 handle, u64 owner) { return ((HostMemory::Block *)h.service.pages(handle, owner)->object)->cpu; }
struct Program {
    u64 owner;
    u32 code, code_va, data, data_va;
    explicit Program(u64 o) : owner(o) {
        CHECK(h.service.create(4096, owner, code, code_va) == Result::Ok && h.service.create(16384, owner, data, data_va, malum_buffer_kind("vertices")) == Result::Ok);
        h.service.pages(code, owner)->cpu_mapped = h.service.pages(data, owner)->cpu_mapped = true;
    }
    // one job of its own kind: writes 'value' to 'to', or hangs
    Result run(u32 to, u32 value, u64 &number, unsigned type = G77_JOB_WRITE_VALUE) {
        u32 *at = (u32 *)cpu(code, owner);
        memset(at, 0, 64);
        g77_job_header(at, type, 1, 0, 0, 0, 0);
        if (type == G77_JOB_WRITE_VALUE) g77_write_value(at, G77_WRITE_U32, to, value);
        CHECK(h.service.sync(code, owner, 0, 0) == Result::Ok);
        return again(number);
    }
    Result again(u64 &number) {
        MalumQueuedCsd q = {};
        q.csd.cfg[0] = code_va, q.bo_count = 2, q.bo_handles[0] = code, q.bo_handles[1] = data;
        return h.service.submit(q, owner, number);
    }
    u32 value(u32 offset = 0) {
        CHECK(h.service.sync(data, owner, 0, 0) == Result::Ok);
        u32 v;
        memcpy(&v, cpu(data, owner) + offset, 4);
        return v;
    }
};
void clock_runs(unsigned halves) { // of the limit for the desktop
    static u64 now = 1000000000;
    while (halves--) {
        h.memory.lock_gpu();
        h.gpu.watch(now += 500000, 1000000);
        h.memory.unlock_gpu();
        h.progress(true);
    }
}

void apart() {
    const u32 spaces = h.service.spaces();
    const u64 bytes = h.memory.live_bytes;
    Program a(Mine), b(Other);
    u64 na, nb;
    CHECK(a.data_va == b.data_va); // the same address, not the same memory
    CHECK(a.run(a.data_va, 11, na) == Result::Ok && b.run(b.data_va, 22, nb) == Result::Ok);
    h.progress(true);
    CHECK(a.value() == 11 && b.value() == 22);
    // what only the desktop has mapped is a fault for the other, and only the other one's jobs fail
    u32 secret, va;
    CHECK(h.service.create(4096, Mine, secret, va) == Result::Ok);
    const u64 failed = h.service.desktop_failed();
    CHECK(b.run(va, 33, nb) == Result::Ok && a.run(a.data_va + 4, 12, na) == Result::Ok);
    h.progress(true);
    Service::Failure f{};
    CHECK(h.service.status(nb).failed && h.service.failure(nb, f) && f.has_address && f.address == va);
    CHECK(f.owner == Other && f.near_va && f.near_va + f.near_bytes <= va && f.near_bytes && !f.gone_bytes); // its own last buffer, not the desktop's
    // and what the program calls it, and that the GPU wanted to write
    char kind[9];
    CHECK(!strcmp(malum_buffer_kind_name(f.near_kind, kind), "vertices"), "%s", kind);
    CHECK(f.access == 3, "%u", f.access);
    CHECK(!strcmp(malum_buffer_kind_name(malum_buffer_kind("longer than eight"), kind), "longer t") && !strcmp(malum_buffer_kind_name('a' | 7 << 8, kind), "a?") && !strcmp(malum_buffer_kind_name(0, kind), "unknown"));
    // a job that uses a buffer after it went away: the report says so
    u32 brief, brief_va;
    CHECK(h.service.create(4096, Other, brief, brief_va) == Result::Ok && h.service.destroy(brief, Other) == Result::Ok);
    CHECK(b.run(brief_va + 8, 34, nb) == Result::Ok);
    h.progress(true);
    CHECK(h.service.failure(nb, f) && f.gone_va == brief_va && f.gone_bytes >= 4096 && f.gone_jobs == 1, "%llu", (unsigned long long)f.gone_jobs);
    CHECK(h.service.status(na).done && !h.service.status(na).failed && a.value(4) == 12 && h.service.desktop_failed() == failed);
    CHECK(h.service.sync(secret, Mine, 0, 0) == Result::Ok && *(u32 *)cpu(secret, Mine) == 0);
    // it hangs and does not stop: the reset costs the desktop nothing that waited behind it
    const u32 resets = h.gpu.resets();
    CHECK(b.run(0, 0, nb, 126) == Result::Ok && a.run(a.data_va + 8, 13, na) == Result::Ok);
    h.progress(true);
    clock_runs(4);
    CHECK(h.gpu.resets() == resets + 1 && h.service.status(nb).failed && !h.service.given_up());
    CHECK(h.service.status(na).done && !h.service.status(na).failed && a.value(8) == 13 && h.service.desktop_failed() == failed);
    // it goes while its job runs: the memory stays until the job has ended
    b.run(b.data_va, 44, nb);
    const u64 with = h.memory.live_bytes;
    h.service.owner_gone(Other);
    CHECK(h.memory.live_bytes == with && h.service.spaces() == spaces + 2);
    h.progress(true);
    CHECK(h.service.status(nb).done && h.service.spaces() == spaces + 1 && h.memory.live_bytes == bytes + 4096 * 2 + 16384);
    h.service.owner_gone(Mine);
    h.service.desktop(Mine);
    CHECK(h.service.spaces() == spaces && h.memory.live_bytes == bytes);
}

void more_than_the_hardware_has() {
    Program desktop(Mine);
    std::vector<Program> all;
    for (u64 o = 100; o < 120; o++) all.emplace_back(o);
    const u32 moves = h.service.moves();
    u64 n;
    for (u32 round = 0; round < 200; round++) {
        Program &p = all[(round * 7 + round / 20) % all.size()];
        CHECK(p.run(p.data_va + 4, round + 1, n) == Result::Ok);
        CHECK(desktop.run(desktop.data_va, round, n) == Result::Ok);
        h.progress(true);
        CHECK(p.value(4) == round + 1 && desktop.value() == round, "round %u", round);
    }
    CHECK(h.service.moves() > moves);
    // all at once: seven get in, the others are told to come again, the desktop always gets in
    unsigned taken = 0, busy = 0;
    for (Program &p : all) {
        const Result r = p.run(p.data_va, 5, n);
        taken += r == Result::Ok, busy += r == Result::Busy;
    }
    CHECK(taken == 7 && busy == 13 && desktop.run(desktop.data_va, 77, n) == Result::Ok, "%u %u", taken, busy);
    h.progress(true);
    CHECK(desktop.value() == 77);
    // One owner cannot fill the queue, all together cannot either.
    taken = 0;
    while (all[0].again(n) == Result::Ok) taken++;
    CHECK(taken == Service::OwnerDepth, "%u", taken);
    for (unsigned i = 1; i < 7; i++) while (all[i].again(n) == Result::Ok) taken++;
    CHECK(taken == Service::Depth - Service::DesktopDepth, "%u", taken);
    for (unsigned i = 0; i < Service::DesktopDepth; i++) CHECK(desktop.again(n) == Result::Ok);
    h.progress(true);
    // who fails too often is not served any more; the others are
    for (unsigned i = 0; i < Service::OwnerFailures; i++) {
        CHECK(all[0].run(0x1000, 1, n) == Result::Ok);
        h.progress(true);
    }
    // More of them at once than there is room for reasons: each has failed, for whoever asks, the first one, too.
    u64 bad;
    Service::Failure why;
    CHECK(all[2].run(0x1000, 1, bad) == Result::Ok);
    for (unsigned i = 1; i < Service::OwnerDepth; i++) CHECK(all[2].again(n) == Result::Ok);
    h.progress(true);
    for (unsigned i = 0; i < Service::OwnerDepth; i++) CHECK(h.service.status(bad + i).done && h.service.status(bad + i).failed, "%u", i);
    CHECK(h.service.failure(n, why) && why.owner == all[2].owner && !why.desktop && !h.service.status(bad - Service::OwnerFailures - 1).failed);
    CHECK(desktop.run(0x1000, 1, n) == Result::Ok);
    h.progress(true);
    CHECK(h.service.status(n).failed && h.service.failure(n, why) && why.desktop);
    CHECK(desktop.run(desktop.data_va, 78, n) == Result::Ok);
    h.progress(true);
    CHECK(!h.service.status(n).failed && desktop.value() == 78);
    CHECK(all[0].run(all[0].data_va, 1, n) == Result::Offline && all[1].run(all[1].data_va, 1, n) == Result::Ok);
    h.progress(true);
    for (Program &p : all) h.service.owner_gone(p.owner);
    h.service.owner_gone(Mine);
    h.service.desktop(Mine);
    CHECK(h.service.spaces() == 0 && h.service.buffers() == 0 && h.memory.live_bytes == 0);
}

// Are pictures whole when they go onto the panel?
void order_of_pictures() {
    constexpr u64 Panel = 77;
    h.service.desktop(Panel);
    Program panel(Panel);
    Pages memory[2];
    u32 drawn[2], shown[2], va;
    for (int i = 0; i < 2; i++) {
        CHECK(h.memory.allocate(16384, memory[i]));
        ((HostMemory::Block *)memory[i].object)->users = 2;
        memory[i].surface = &memory[i];
        CHECK(h.service.adopt(memory[i], Mine, drawn[i], va) == Result::Ok && h.service.adopt(memory[i], Panel, shown[i], va) == Result::Ok);
    }
    const Job j = null_jobs(2);
    u64 n;
    const auto draw = [&](u32 picture, u32 mark = 0) {
        MalumQueuedCl q = render(j, true);
        q.bo_handles[q.bo_count++] = picture | mark;
        if (mark) q.flags |= MALUM_JOB_MARKS_READS;
        CHECK(h.service.submit(q, Mine, n) == Result::Ok);
    };
    // As mt6893_display.cpp does it: WindowServer's swap; some time later the panel's job; when that has ended the surface is free.
    const auto swap = [&](int i) { return h.service.hand_over(&memory[i]); };
    const auto panel_job = [&](int i) {
        MalumQueuedCsd q = {};
        q.csd.cfg[0] = panel.code_va, q.bo_count = 3, q.bo_handles[0] = panel.code, q.bo_handles[1] = panel.data, q.bo_handles[2] = shown[i];
        CHECK(h.service.submit(q, Panel, n, shown[i]) == Result::Ok);
    };
    const auto all_end = [&] {
        for (unsigned t = 0; h.service.busy() && t < 200; t++) clock_runs(1);
        CHECK(!h.service.busy());
    };
    const auto counted = [&](u64 pictures, u64 early, u64 late, u64 again) {
        all_end();
        const auto o = h.service.order();
        CHECK(o.pictures == pictures && o.early == early && o.late == late && o.again == again, "%llu pictures, %llu early, %llu late, %llu again", o.pictures, o.early, o.late, o.again);
    };
    CHECK(panel.run(panel.data_va, 1, n) == Result::Ok);
    draw(drawn[0]), draw(drawn[0]);
    u64 has = swap(0);
    panel_job(0), draw(drawn[1]), draw(drawn[1]), all_end(), h.service.let_go(has); // the next picture is drawn meanwhile
    has = swap(1), panel_job(1), all_end(), h.service.let_go(has);
    counted(2, 0, 0, 0);
    draw(drawn[0]), draw(drawn[1], MALUM_JOB_READS); // the old picture may be drawn into again, and the new one read
    has = swap(0), panel_job(0), all_end(), h.service.let_go(has);
    counted(3, 0, 0, 0);
    // WindowServer takes the surface that was shown last, as it is free again. The panel has its copy.
    draw(drawn[0]), draw(drawn[1]);
    has = swap(0), panel_job(0), all_end(), h.service.let_go(has);
    counted(4, 0, 0, 1);
    // Two surfaces and a display that is busy: the next picture waits for a panel buffer, and the one before it is free.
    draw(drawn[1]);
    has = swap(1), draw(drawn[0]), panel_job(1), all_end(), h.service.let_go(has);
    counted(5, 0, 0, 1);
    // This is what must not happen: a picture is drawn into between its swap and its panel job...
    has = swap(0), draw(drawn[0]), panel_job(0), all_end(), h.service.let_go(has);
    counted(6, 0, 1, 1);
    // ... or while the panel's job reads it.
    has = swap(1), panel_job(1), draw(drawn[1]), all_end(), h.service.let_go(has);
    counted(7, 0, 2, 1);
    // Also when the CPU copies it, and nobody sends a panel job; and a job that ends only after the display let go of it.
    has = swap(0), draw(drawn[0]), h.service.let_go(has);
    counted(7, 0, 3, 1);
    // Many pictures later the old entries are gone, and an unknown number does no harm.
    for (int i = 0; i < 20; i++) has = swap(i % 2), h.service.let_go(has);
    h.service.let_go(has - 8), h.service.let_go(has + 1), h.service.let_go(0);
    draw(drawn[0]);
    counted(7, 0, 3, 1);
    // The panel's job waits for a drawing job that hangs, until that is stopped.
    g77_job_header((u32 *)(cpu(j.handle, Mine) + 128), 125, 1, 0, 0, 0, 0);
    CHECK(h.service.sync(j.handle, Mine, 0, 0) == Result::Ok);
    draw(drawn[0]), has = swap(0), panel_job(0), all_end(), h.service.let_go(has);
    counted(8, 0, 3, 1);
    // a CPU that locks a surface waits for the newest job that writes into it, not for one that reads it. The caches forget the
    // surface also when that job has ended before anybody asked, once, and when the writer's buffer goes away.
    const auto cleaned = [&](auto &&what) { const u64 b = h.memory.synced_bytes; what(); return h.memory.synced_bytes - b; };
    const u32 clean = MALUM_JOB_CLEAN;
    const auto quiet = [&](u32 picture, u32 mark) { // as the plug-in does it: no maintenance by the kernel
        MalumQueuedCl q = render(j, true);
        q.bo_handles[0] |= clean, q.bo_handles[q.bo_count++] = picture | clean | mark;
        q.flags |= MALUM_JOB_MARKS_READS | MALUM_JOB_MARKS_CLEAN;
        CHECK(h.service.submit(q, Mine, n) == Result::Ok);
    };
    // An owner that never said that it relies on the lock: all that was drawn until here, and the panel's job. Nobody waits for those.
    draw(drawn[0]), quiet(drawn[1], 0), panel_job(0);
    CHECK(!h.service.writer(&memory[0]) && !h.service.user(&memory[0]) && !h.service.writer(&memory[1]) && !h.service.user(&memory[1]));
    all_end();
    CHECK(h.service.relies_on_lock(Mine) == Result::Ok);
    panel_job(0); // still not
    CHECK(!h.service.user(&memory[0]));
    CHECK(h.service.relies_on_lock(Panel) == Result::Ok);
    panel_job(0); // only reads the picture
    CHECK(h.service.user(&memory[0]) == n && !h.service.writer(&memory[0]));
    all_end();
    h.service.to_cpu(&memory[0]), h.service.to_cpu(&memory[1]);
    CHECK(!h.service.writer(&memory[0]) && !h.service.writer(&memory[1]) && !h.service.writer(nullptr));
    const auto before = h.service.cleaned();
    CHECK(cleaned([&] { quiet(drawn[0], 0); }) == 0);
    // what the driver reports: nothing cleaned, all of it spared; without marks as many bytes as the caches saw
    const auto spared = h.service.cleaned();
    CHECK(spared.jobs == before.jobs + 1 && spared.before == before.before && spared.after == before.after && spared.spared > before.spared);
    const u64 writes = n;
    quiet(drawn[0], MALUM_JOB_READS), quiet(drawn[1], 0);
    CHECK(h.service.writer(&memory[0]) == writes && h.service.writer(&memory[1]) == n);
    CHECK(h.service.user(&memory[0]) == writes + 1 && h.service.user(&memory[1]) == n && !h.service.user(nullptr));
    CHECK(cleaned([&] { h.service.to_cpu(&memory[1]); }) == 16384 && h.service.writer(&memory[1]) == n); // it still draws
    CHECK(cleaned(all_end) == 0);
    CHECK(h.service.writer(&memory[0]) == writes && h.service.status(writes).done);
    CHECK(cleaned([&] { h.service.to_cpu(&memory[0]), h.service.to_cpu(&memory[0]); }) == 16384 && !h.service.writer(&memory[0]));
    CHECK(cleaned([&] { CHECK(h.service.destroy(drawn[1], Mine) == Result::Ok); }) == 16384 && !h.service.writer(&memory[1]));
    h.service.to_cpu(&h), h.service.to_cpu(nullptr);
    h.service.owner_gone(Mine), h.service.owner_gone(Panel);
    h.service.desktop(Mine);
}

// Programs come, work, fail, hang and go in any order; what the desktop draws is always right.
void any_order(unsigned seed) {
    srand(seed);
    Program desktop(Mine);
    const u64 failed = h.service.desktop_failed();
    std::map<u64, Program> live;
    u64 next = 1000, n;
    u32 drawn = 0;
    for (unsigned i = 0; i < 1500; i++) {
        const auto pick = [&] { return std::next(live.begin(), rand() % live.size()); };
        switch (rand() % 8) {
        case 0: if (live.size() < 14) { live.emplace(next, Program(next)); next++; } break;
        case 1: if (live.size() && rand() % 3 == 0) { auto p = pick(); h.service.owner_gone(p->first); live.erase(p); } break;
        case 2: case 3: if (live.size()) {
            Program &p = pick()->second;
            const int dice = rand() % 40;
            const Result r = p.run(dice == 0 ? 0x1000 : p.data_va, i, n, dice == 1 ? 126 : dice == 2 ? 125 : G77_JOB_WRITE_VALUE);
            CHECK(r == Result::Ok || r == Result::Busy || r == Result::Offline);
        } break;
        case 4: case 5:
            // finish the last picture first: its job is overwritten
            for (unsigned t = 0; h.service.busy() && t < 200; t++) clock_runs(1);
            CHECK(desktop.value() == drawn, "seed %u step %u", seed, i);
            CHECK(desktop.run(desktop.data_va, drawn = i + 1, n) == Result::Ok);
            break;
        default: h.progress(false);
        }
    }
    for (unsigned t = 0; h.service.busy() && t < 200; t++) clock_runs(1);
    CHECK(!h.service.busy() && desktop.value() == drawn && h.service.desktop_failed() == failed);
    for (auto &p : live) h.service.owner_gone(p.first);
    h.service.owner_gone(Mine);
    h.service.desktop(Mine);
    CHECK(h.service.spaces() == 0 && h.service.buffers() == 0 && h.memory.live_bytes == 0);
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

// One that takes every buffer it can get (Maps did, and Safari's page went gray): those that have few still get theirs.
void takes_all_buffers() {
    Program desktop(Mine), greedy(100), modest(101);
    u32 handle, va, got = 0;
    while (h.service.create(4096, greedy.owner, handle, va) == Result::Ok) got++;
    const u32 others = Service::Buffers - Service::DesktopBuffers;
    CHECK(got + 4 == others - Service::OthersBuffers, "%u", got);
    for (u32 i = 0; i < Service::OthersBuffers - 100; i++) CHECK(h.service.create(4096, modest.owner, handle, va) == Result::Ok, "%u", i);
    Program late(102);
    u64 n;
    CHECK(late.run(late.data_va, 5, n) == Result::Ok);
    h.progress(true);
    CHECK(late.value() == 5);
    for (u32 i = 0; i < 1000; i++) CHECK(h.service.create(4096, desktop.owner, handle, va) == Result::Ok, "%u", i);
    for (u64 o : {u64{100}, u64{101}, u64{102}, u64{Mine}}) h.service.owner_gone(o);
    CHECK(h.service.spaces() == 0 && h.service.buffers() == 0 && h.memory.live_bytes == 0);
    h.service.desktop(Mine);
}

// malum_gpu_desktop_fault: so many of the desktop's jobs fail, no other's and not the display driver's, and then it goes on.
void spoiled_desktop() {
    constexpr u64 Display = 77;
    h.service.desktop(Display);
    Program desktop(Mine), other(Other), display(Display);
    const u64 failed = h.service.desktop_failed(), all = h.service.failed();
    const u32 resets = h.gpu.resets();
    h.service.spoil_desktop(4, Display);
    u64 n, seen = 0;
    for (u32 i = 1; i <= 6; i++) {
        CHECK(other.run(other.data_va, 100 + i, n) == Result::Ok && display.run(display.data_va, 200 + i, n) == Result::Ok);
        const u32 before = desktop.value();
        CHECK(desktop.run(desktop.data_va, i, n) == Result::Ok);
        h.progress(true);
        Service::Failure f{};
        CHECK(h.service.status(n).done && h.service.status(n).failed == (i <= 4) && desktop.value() == (i <= 4 ? before : i));
        CHECK(i > 4 || (h.service.failure(n, f) && f.has_address && f.address >> 32));
        seen += i <= 4;
        CHECK(other.value() == 100 + i && display.value() == 200 + i);
    }
    CHECK(seen == 4 && !h.service.spoil_left() && h.service.desktop_failed() == failed + 4 && h.service.failed() == all + 4 && h.gpu.resets() == resets && !h.service.given_up());
    h.service.owner_gone(Display), h.service.owner_gone(Other);
}

int main() {
    owners();
    long_job();
    vertex_waits();
    released_under_a_job();
    full_queue();
    dies_in_submit();
    h.service.owner_gone(Mine), h.service.owner_gone(Other);
    h.service.desktop(Mine);
    apart();
    spoiled_desktop();
    more_than_the_hardware_has();
    order_of_pictures();
    takes_all_buffers();
    for (unsigned seed = 0; seed < 60; seed++) any_order(seed);
    CHECK(h.service.buffers() == 0 && h.memory.live_bytes == 0, "%u buffers, %llu bytes left", h.service.buffers(), h.memory.live_bytes);
    flush_waits();
    never_resets();
    puts(errors ? "service: FAILED" : "service: as expected");
    return errors != 0;
}
