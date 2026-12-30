// SPDX-License-Identifier: MIT
// g77_jm.cpp against a model of the job manager, the MMU and a memory that the GPU does not snoop.
#include "model.h"
#include <functional>
#include <memory>
#include <stdio.h>
#include <stdlib.h>
#include <vector>
using namespace g77;

int errors;

struct Log : Events {
    struct Entry { Slot slot; u32 number, status; };
    std::vector<Entry> jobs;
    std::vector<std::pair<unsigned, u64>> faults;
    std::function<void(const Entry &)> look; // at the moment a job is reported
    void job_finished(Slot slot, u32 number, void *, u32 status) override {
        jobs.push_back({slot, number, status});
        if (look) look(jobs.back());
    }
    void mmu_fault(unsigned as, u32, u64 address) override { faults.push_back({as, address}); }
};

static void tables() {
    Memory m(4096);
    PageTable t;
    CHECK(t.init(m));
    struct Range { u64 pa, size; };
    std::map<u64, Range> maps;
    srand(1);
    Model g(m); // only its walker
    for (int round = 0; round < 4000; round++) {
        const u64 va = (u64)(rand() % 64) * 0x200000 + (rand() % 3 ? (rand() % 512) * 0x1000ull : 0) + (rand() % 2 ? 0x7f0000000000ull : 0);
        const u64 size = (1 + rand() % (rand() % 4 ? 40 : 1500)) * 0x1000ull;
        const u64 pa = 0x200000000ull + (rand() % 2 ? va % 0x40000000 : (rand() % 100000) * 0x1000ull);
        bool overlap = false;
        for (auto &[v, x] : maps) overlap |= va < v + x.size && v < va + size;
        const bool ok = t.map(va, pa, size, MapWrite);
        CHECK(ok == !overlap, "map %llx + %llx", va, size);
        if (ok) maps[va] = {pa, size};
        if (maps.size() > 20) {
            auto i = maps.begin();
            std::advance(i, rand() % maps.size());
            t.unmap(i->first, i->second.size);
            maps.erase(i);
        }
        if (round % 50) continue;
        // everything mapped is found by a walk in RAM, and one page around it is not unless mapped
        g.as[0] = {t.root(), true};
        for (auto &[v, x] : maps)
            for (u64 o = 0; o < x.size; o += 0x1000) {
                g.tlb.clear();
                g.translate(0, v + o, false);
                CHECK(g.tlb.size() == 1 && (g.tlb.begin()->second & 0xfffffffff000ull) == x.pa + o);
            }
    }
    for (auto &[v, x] : maps) t.unmap(v, x.size);
    g.tlb.clear();
    for (u64 v = 0; v < 64 * 0x200000ull; v += 0x1000) CHECK(!g.translate(0, v, false) && g.tlb.empty());
    t.destroy();
    CHECK(m.used == 0, "%zu table pages lost", m.used);
}

struct Rig {
    Memory m{2048};
    Model g{m};
    Log log;
    Gpu gpu{g, log};
    PageTable t[2];
    u64 data[2]; // 1 MiB each at VA 0x10000000
    static constexpr u64 VA = 0x10000000;
    Rig() {
        for (int i = 0; i < 2; i++) {
            CHECK(t[i].init(m));
            data[i] = 0;
            for (int p = 0; p < 256; p++) {
                const u64 pa = m.alloc();
                if (!p) data[i] = pa;
                CHECK(pa == data[i] + p * 4096ull || p);
                pages[i].push_back(pa);
                CHECK(t[i].map(VA + p * 4096ull, pa, 4096, MapWrite));
            }
        }
        CHECK(gpu.start() == Gpu::Error::None);
        CHECK(gpu.bind(0, t[0]) && gpu.bind(1, t[1]));
    }
    std::vector<u64> pages[2];
    u32 *at(int as, u32 off) { return (u32 *)m.at(pages[as][off >> 12]) + (off & 4095) / 4; }
    u32 result(int as, u32 off) { return *(u32 *)m.gpu(pages[as][off >> 12] + (off & 4095)); }
    u64 job(int as, u32 slot_index, unsigned type, u32 value, u64 target) { // at 256 * index
        u32 *j = at(as, slot_index * 256);
        memset(j, 0, 256);
        g77_job_header(j, type, 1, 0, 0, 0, 0);
        if (type == G77_JOB_WRITE_VALUE) g77_write_value(j, G77_WRITE_U32, target, value);
        m.clean((u64 *)j, 32);
        return VA + slot_index * 256;
    }
    void run() { // until nothing moves
        for (bool moved = true; moved;) {
            moved = (int)g.step(0) | (int)g.step(1);
            if (g.read(0x200c)) gpu.mmu_interrupt(), moved = true;
            if (g.raw) gpu.job_interrupt(), moved = true;
        }
    }
};

// The reset and the power-up with signs that come late, wrongly or never.
struct Bare { // a GPU that nobody has started
    Memory m{64};
    Model g{m};
    Log log;
    Gpu gpu{g, log};
    PowerModel &p = g.power;
    bool parts() { return p.ready(PowerModel::L2) == 1 && p.ready(PowerModel::Cores) == 0x660067 && p.ready(PowerModel::Tiler) == 1; }
    bool off() { return !g.r[0x028] && !g.r[0x1008] && !g.r[0x2008]; } // no interrupt
};
static void bring_ups() {
    using Error = Gpu::Error;
    using bring_up::Failure;
    {   // everything as usual, with leftovers
        Bare b;
        b.g.gpu_raw = 0x81 | 1u << 17;
        CHECK(b.gpu.start() == Error::None && b.parts() && !b.gpu.dead() && !b.gpu.stuck() && b.p.soft == 2 && !b.p.hard);
        CHECK(b.g.r[0x028] == 0x81 && b.g.r[0x1008] == 0x30003 && b.g.r[0x2008] == ~0u && !(b.g.gpu_raw & 0x81));
        const auto &one = b.gpu.first_bring_up(), &two = b.gpu.last_bring_up();
        for (const auto *u : {&one, &two}) {
            const auto &w = u->power.waits;
            CHECK(u->reset.fine() && u->power.fine() && !u->reset.needed_hard_reset);
            CHECK(u->reset.waits.soft_reset >= 23 && u->reset.waits.soft_reset < 27 && w.l2 >= 11 && w.l2 < 15 && w.cores >= 9 && w.cores < 13 && w.tiler >= 5 && w.tiler < 9);
        }
        // the first one found everything off, the second one what the first had left, for the moment that this model gives it
        CHECK(!one.reset.ready_after_reset.l2 && !two.reset.ready_after_reset.l2);
        b.p.stale_us = 5;
        CHECK(b.gpu.start() == Error::None && b.parts());
        CHECK(two.reset.ready_after_reset.l2 == 1 && two.reset.ready_after_reset.cores == 0x660067 && two.reset.ready_after_reset.tiler == 1 && two.power.waits.settle >= 4);
        CHECK(one.reset.ready_after_reset.l2 == 1);
        CHECK(b.gpu.halt() && b.off() && b.gpu.last_bring_up().reset.fine() && b.gpu.last_bring_up().power.last_offset == 0); // a reset alone
    }
    {   // as late as it may be
        Bare b;
        b.p.soft_us = 9900, b.p.on_us[0] = b.p.on_us[1] = b.p.on_us[2] = 4900;
        CHECK(b.gpu.start() == Error::None && b.parts() && !b.p.hard);
    }
    {   // a reset that opens the masks: PowerModel::on() and the end look at them
        Bare b;
        b.p.opens_masks = true;
        CHECK(b.gpu.start() == Error::None && b.parts() && b.g.r[0x028] == 0x81);
        CHECK(b.gpu.halt() && b.off());
    }
    {   // only the hard reset
        Bare b;
        b.p.soft_fails = true;
        CHECK(b.gpu.start() == Error::None && b.parts() && !b.gpu.stuck() && b.p.soft == 2 && b.p.hard == 2);
        CHECK(b.gpu.first_bring_up().reset.needed_hard_reset && b.gpu.last_bring_up().reset.needed_hard_reset);
    }
    {   // none: no request for power, no second try, and the GPU may still write
        Bare b;
        b.p.fails = true;
        const u32 writes = b.g.writes;
        CHECK(b.gpu.start() == Error::Reset && b.gpu.stuck() && b.gpu.dead() && b.p.soft == 1 && b.p.hard == 1 && b.g.us < 25000 && b.g.writes - writes < 10);
        CHECK(b.gpu.first_bring_up().reset.failure == Failure::reset && b.gpu.last_bring_up().reset.failure == Failure::reset);
        CHECK(!b.gpu.halt());
        b.p.fails = false, b.gpu.allow_start();
        CHECK(b.gpu.start() == Error::None && !b.gpu.stuck() && b.parts());
    }
    const struct { PowerModel::Part part; u32 bits; Error error; } bad[] = {
        {PowerModel::L2, 1, Error::L2}, {PowerModel::Cores, 0x660067, Error::Shader}, {PowerModel::Cores, 0x400000, Error::Shader}, {PowerModel::Tiler, 1, Error::Tiler}};
    for (const auto &x : bad) { // a part that never comes: reset, so nothing writes, and off for the CPU
        Bare b;
        b.p.never[x.part] = x.bits;
        CHECK(b.gpu.start() == x.error && !b.gpu.stuck() && b.gpu.dead() && b.off() && b.g.us < 8000 && b.p.soft == 1);
        CHECK(!b.gpu.first_bring_up().power.fine() && b.gpu.halt());
        b.p.never[x.part] = 0, b.gpu.allow_start();
        CHECK(b.gpu.start() == Error::None && b.parts());
    }
    for (int part : {0, 1, 2}) { // ready once, and gone again
        Bare b;
        b.p.lose = part;
        CHECK(b.gpu.start() == Error::LostAgain && !b.gpu.stuck() && b.gpu.dead() && b.off(), "part %d", part);
    }
    {
        Bare b;
        b.g.cores = 0;
        CHECK(b.gpu.start() == Error::NoParts && b.gpu.dead() && b.off());
    }
    for (int kind = 0; kind < 4; kind++) { // a hang, and then: a good reset, a hard one, cores that do not come, no reset
        auto r = std::make_unique<Rig>();
        CHECK(r->gpu.submit(Vertex, {.chain = r->job(0, 1, 126, 0, 0)}) == 1);
        CHECK(r->gpu.submit(Vertex, {.chain = r->job(0, 2, G77_JOB_WRITE_VALUE, 0x77, Rig::VA + 0x80000)}) == 2);
        CHECK(r->gpu.submit(Vertex, {.chain = r->job(0, 3, G77_JOB_WRITE_VALUE, 0x78, Rig::VA + 0x80004)}) == 3);
        r->run();
        PowerModel &p = r->g.power;
        p.soft_fails = kind == 1, p.never[0] = kind == 2 ? 1 : 0, p.fails = kind == 3;
        const u64 us = r->g.us;
        for (u64 t = 0; t < 2000000; t += 100000) r->gpu.watch(t + 9000000000ull, 500000);
        r->run();
        CHECK(r->gpu.resets() == 1 && r->gpu.dead() == (kind > 1) && r->gpu.stuck() == (kind == 3) && r->g.us - us < 35000);
        CHECK(r->log.jobs.size() == 3 && !r->gpu.queued(Vertex) && r->log.jobs[0].status == Terminated);
        CHECK((r->log.jobs[2].status == Done) == (kind < 2) && (r->result(0, 0x80004) == 0x78) == (kind < 2));
        CHECK(r->gpu.last_bring_up().reset.needed_hard_reset == (kind & 1) && r->gpu.last_bring_up().power.fine() == (kind != 2));
        CHECK(r->gpu.halt() == (kind != 3));
    }
}

static void simple() {
    auto r = std::make_unique<Rig>();
    CHECK(r->g.resets == 2);
    const u32 out = 0x80000;
    // the first job runs, and two jobs are in the hardware without an interrupt between them
    CHECK(r->gpu.submit(Vertex, {.chain = r->job(0, 1, G77_JOB_WRITE_VALUE, 0x11, Rig::VA + out)}) == 1);
    CHECK(r->gpu.submit(Vertex, {.chain = r->job(0, 2, G77_JOB_WRITE_VALUE, 0x22, Rig::VA + out + 4)}) == 2);
    CHECK(r->g.s[1].pending);
    while (r->g.step(1)) {}
    CHECK(r->log.jobs.empty());
    r->gpu.job_interrupt(); // one interrupt for both
    CHECK(r->log.jobs.size() == 2 && r->log.jobs[1].status == Done);
    CHECK(r->result(0, out) == 0x11 && r->result(0, out + 4) == 0x22);
    // a page fault: the job ends, the other address space goes on
    r->gpu.submit(Fragment, {.chain = r->job(0, 3, G77_JOB_WRITE_VALUE, 1, 0xdead0000)});
    r->gpu.submit(Fragment, {.chain = r->job(1, 3, G77_JOB_WRITE_VALUE, 0x33, Rig::VA + out), .as = 1});
    r->run();
    CHECK(r->log.faults.size() == 1 && r->log.faults[0].second == 0xdead0000);
    CHECK(r->log.jobs[2].status == Terminated && r->log.jobs[3].status == Done && r->result(1, out) == 0x33);
    // a fragment job whose vertex job failed is not run
    const u32 bad = r->gpu.submit(Vertex, {.chain = r->job(0, 4, 99, 0, 0)});
    r->gpu.submit(Fragment, {.chain = r->job(0, 5, G77_JOB_WRITE_VALUE, 0x55, Rig::VA + out + 8), .after_slot = Vertex, .after = bad});
    CHECK(!r->g.s[0].pending);
    r->run();
    CHECK(r->log.jobs[4].status == 0x58 && r->log.jobs[5].status == Terminated && r->result(0, out + 8) == 0);
    // stale translations are gone after a flush
    r->gpu.submit(Vertex, {.chain = r->job(0, 6, G77_JOB_WRITE_VALUE, 0x65, Rig::VA + 0x90010)});
    r->run();
    CHECK(r->result(0, 0x90010) == 0x65);
    r->t[0].unmap(Rig::VA + 0x90000, 4096);
    r->t[0].map(Rig::VA + 0x90000, r->pages[0][0x91], 4096, MapWrite);
    CHECK(r->gpu.flush(0, Rig::VA + 0x90000, 4096));
    r->gpu.submit(Vertex, {.chain = r->job(0, 6, G77_JOB_WRITE_VALUE, 0x66, Rig::VA + 0x90010)});
    r->run();
    CHECK(r->result(0, 0x91010) == 0x66 && r->result(0, 0x90010) == 0x65);
    // hangs: one that can be stopped, one that needs a reset; the job behind it still runs
    for (unsigned type : {125u, 126u}) {
        const size_t n = r->log.jobs.size();
        const u32 before = r->gpu.resets();
        r->gpu.submit(Vertex, {.chain = r->job(0, 7, type, 0, 0)});
        r->gpu.submit(Vertex, {.chain = r->job(0, 8, G77_JOB_WRITE_VALUE, type, Rig::VA + out + 12)});
        for (u64 t = 0; t < 2000000; t += 100000) { r->run(); r->gpu.watch(t + type * 10000000ull, 500000); }
        CHECK(r->log.jobs.size() == n + 2 && r->log.jobs[n].status == Terminated && r->log.jobs[n + 1].status == Done);
        CHECK(r->result(0, out + 12) == type && r->gpu.resets() - before == (type == 126));
    }
    // A job that waits for a translation. Its address space is switched off, once, and the other one's reports stay on. If not
    // even that ends it, the reset does. Then the next job runs, and the next fault is reported again.
    for (unsigned ignored : {0u, 1u})
        for (bool repeats : {false, true}) {
            const size_t n = r->log.jobs.size(), faults = r->log.faults.size();
            const u32 before = r->gpu.resets();
            r->g.offs_ignored = ignored, r->g.repeats = repeats;
            r->gpu.submit(Vertex, {.chain = r->job(0, 11, G77_JOB_WRITE_VALUE, 1, 0xdead0000)});
            r->gpu.submit(Vertex, {.chain = r->job(0, 12, G77_JOB_WRITE_VALUE, 0x90 + ignored, Rig::VA + out + 24)});
            r->run();
            CHECK(r->log.faults.size() == faults + 1);
            CHECK(r->g.r[0x2008] == (ignored ? ~0x10001u : ~0u) && (r->log.jobs.size() == n + 2) == !ignored);
            for (u64 t = 0; t < 2000000; t += 100000) { r->run(); r->gpu.watch(t + (4 * n + ignored) * 100000000ull, 500000); }
            CHECK(r->log.jobs.size() == n + 2 && r->log.jobs[n].status == Terminated && r->log.jobs[n + 1].status == Done);
            CHECK(r->result(0, out + 24) == 0x90 + ignored && r->gpu.resets() - before == ignored && r->g.r[0x2008] == ~0u);
        }
    {   // a job that has run for long before it faults has its time to react, too
        const u32 before = r->gpu.resets();
        const u64 t = 700000000000ull;
        r->g.offs_ignored = 1;
        r->gpu.submit(Vertex, {.chain = r->job(0, 11, G77_JOB_WRITE_VALUE, 1, 0xdead0000)});
        r->gpu.watch(t, 500000);
        r->run();
        r->gpu.watch(t + 400000, 500000);
        CHECK(r->gpu.resets() == before);
        r->gpu.watch(t + 400000 + 70000, 500000);
        CHECK(r->gpu.resets() == before + 1);
        r->run();
    }
    // A second report comes late, when the job is ending. It is not taken for one of the next job, whose own fault is reported.
    for (bool good : {true, false}) {
        const size_t n = r->log.jobs.size(), faults = r->log.faults.size();
        const u32 before = r->gpu.resets();
        r->gpu.submit(Vertex, {.chain = r->job(0, 14, G77_JOB_WRITE_VALUE, 1, 0xdead0000)});
        r->gpu.submit(Vertex, {.chain = r->job(0, 15, G77_JOB_WRITE_VALUE, 0x79, good ? Rig::VA + out + 20 : 0xbad0000)});
        while (!r->g.mmu_raw) r->g.step(1);
        r->gpu.mmu_interrupt();
        CHECK(!r->g.s[1].active);
        r->g.mmu_raw |= 1; // late
        r->run();
        CHECK(r->log.jobs.size() == n + 2 && r->log.jobs[n].status == Terminated && r->gpu.resets() == before);
        CHECK(r->log.jobs.back().status == (good ? Done : Terminated) && (!good || r->result(0, out + 20) == 0x79));
        CHECK(r->log.faults.size() == faults + (good ? 1 : 2) && (good || r->log.faults.back().second == 0xbad0000));
    }
    {   // the watch stops a job that hangs, just as it reports a fault: the report is this job's, and the next one runs
        const size_t n = r->log.jobs.size(), faults = r->log.faults.size();
        r->gpu.submit(Vertex, {.chain = r->job(0, 14, 125, 0, 0)});
        r->gpu.submit(Vertex, {.chain = r->job(0, 15, G77_JOB_WRITE_VALUE, 0x7b, Rig::VA + out + 20)});
        r->g.step(1), r->g.step(1);
        r->gpu.watch(800000000000ull, 500000), r->gpu.watch(800000600000ull, 500000);
        r->g.mmu_raw |= 1;
        r->run();
        CHECK(r->log.faults.size() == faults + 1 && r->log.jobs.size() == n + 2 && r->log.jobs.back().status == Done);
        CHECK(r->result(0, out + 20) == 0x7b);
    }
    {   // the MMU stops answering: the interrupt does not wait for it, watch() resets, and the next job runs
        const size_t n = r->log.jobs.size();
        const u32 before = r->gpu.resets();
        r->gpu.submit(Vertex, {.chain = r->job(0, 12, G77_JOB_WRITE_VALUE, 1, 0xdead0000)});
        while (!r->g.mmu_raw) r->g.step(1);
        r->g.mmu_busy = true;
        const u64 us = r->g.us;
        r->gpu.mmu_interrupt();
        CHECK(r->g.us - us <= 60 && r->gpu.resets() == before);
        r->gpu.watch(4000000000ull, 500000);
        CHECK(r->gpu.resets() == before + 1);
        r->gpu.submit(Vertex, {.chain = r->job(0, 13, G77_JOB_WRITE_VALUE, 0x77, Rig::VA + out + 16)});
        r->run();
        CHECK(r->log.jobs.size() == n + 2 && r->result(0, out + 16) == 0x77);
        // before a flush: no translation may survive it, so it resets
        r->g.mmu_busy = true;
        const u64 start = r->g.us;
        CHECK(r->gpu.flush(0, Rig::VA + 0x90000, 4096) && r->gpu.resets() == before + 2 && r->g.us - start < 30000);
    }
    {   // a job has faulted when a flush begins: it is answered first, and no reset is needed, unless the job stays
        r->g.lock_waits = true;
        for (unsigned ignored : {0u, 1u}) {
            const size_t n = r->log.jobs.size(), faults = r->log.faults.size();
            const u32 before = r->gpu.resets(), waiting = r->g.resets_while_waiting;
            r->g.offs_ignored = ignored;
            r->gpu.submit(Vertex, {.chain = r->job(0, 12, G77_JOB_WRITE_VALUE, 1, 0xdead0000)});
            r->gpu.submit(Vertex, {.chain = r->job(0, 13, G77_JOB_WRITE_VALUE, 0x7a + ignored, Rig::VA + out + 16)});
            while (!r->g.mmu_raw) r->g.step(1);
            CHECK(r->gpu.flush(0, Rig::VA + 0x90000, 4096) && r->gpu.resets() == before + ignored);
            CHECK(r->log.faults.size() == faults + 1 && r->log.faults.back().second == 0xdead0000);
            CHECK(r->g.resets_while_waiting - waiting == ignored); // only after the stop had its time
            r->run();
            CHECK(r->log.jobs.size() == n + 2 && r->log.jobs[n].status == Terminated && r->log.jobs[n + 1].status == Done);
            CHECK(r->result(0, out + 16) == 0x7a + ignored);
        }
        r->g.lock_waits = false;
    }
    {   // halt() ends all jobs, and start() stays without effect
        const size_t n = r->log.jobs.size();
        for (int i = 0; i < 5; i++) r->gpu.submit(Vertex, {.chain = r->job(0, 10, 126, 0, 0)});
        r->g.step(1), r->g.step(1);
        CHECK(r->gpu.halt() && !r->gpu.stuck() && r->log.jobs.size() == n + 5 && !r->gpu.queued(Vertex));
        CHECK(r->gpu.start() == Gpu::Error::Halted && r->gpu.dead() && r->gpu.halt() && r->gpu.flush(0, Rig::VA, 4096));
        r->gpu.allow_start();
        CHECK(r->gpu.start() == Gpu::Error::None);
    }
    {   // an interrupt that cannot be cleared does not keep the handler
        r->g.raw_stuck = 1;
        const u32 reads = r->g.reads;
        r->gpu.job_interrupt();
        CHECK(r->g.reads - reads < 100);
        r->g.raw_stuck = 0;
        r->gpu.submit(Vertex, {.chain = r->job(0, 13, G77_JOB_WRITE_VALUE, 0x78, Rig::VA + out + 16)});
        r->run();
        CHECK(r->result(0, out + 16) == 0x78);
    }
    // a GPU that does not reset: every job ends, new ones are refused
    r->gpu.submit(Vertex, {.chain = r->job(0, 9, 126, 0, 0)});
    for (int i = 0; i < 9; i++) r->gpu.submit(Vertex, {.chain = r->job(0, 10, G77_JOB_NULL, 0, 0)});
    r->run();
    r->g.reset_fails = true;
    for (u64 t = 0; t < 2000000; t += 100000) r->gpu.watch(t + 9000000000ull, 500000);
    CHECK(r->gpu.dead() && !r->gpu.queued(Vertex) && !r->gpu.submit(Vertex, {.chain = 1}));
    CHECK(r->gpu.stuck() && !r->gpu.halt() && !r->gpu.flush(0, Rig::VA, 4096));
}

// malum_gpu_order, and a slot that shows nothing while it takes over the next job.
// The cores off between jobs. The model checks that no job starts without them, and that they do not go off under one.
static void rests() {
    auto r = std::make_unique<Rig>();
    const u32 out = 0x80000;
    const auto job = [&](u32 i) { return r->gpu.submit(Vertex, {.chain = r->job(0, i, G77_JOB_WRITE_VALUE, i, Rig::VA + out + 4 * i)}); };
    for (u32 i = 1; i <= 200; i++) {
        CHECK(r->gpu.lie_down() && r->gpu.lies() && !r->gpu.lie_down());
        CHECK(!r->g.read(0x140) && !r->g.read(0x150) && r->g.read(0x160)); // the L2 stays
        CHECK(job(i) == i);
        r->run();
        r->gpu.hold(true), r->gpu.hold(false); // a change of the clock starts nothing either
        r->gpu.watch(i * 1000000ull, 500000);
        CHECK(r->log.jobs.size() == i - 1 && r->gpu.queued(Vertex) == 1);
        CHECK(r->gpu.flush(0, Rig::VA, 4096)); // memory comes and goes meanwhile
        r->gpu.get_up();
        CHECK(!r->gpu.lies() && !r->gpu.lie_down()); // not under a job
        r->run();
        CHECK(r->log.jobs.size() == i && r->log.jobs.back().status == Done && r->result(0, out + 4 * i) == i);
    }
    CHECK(r->g.rests == 200 && r->g.resets == 2);
    r->gpu.hold(true);
    CHECK(!r->gpu.lie_down());
    r->gpu.hold(false);
    r->g.caches_stuck = true; // they do not say that they are clean: the cores stay
    CHECK(!r->gpu.lie_down() && r->g.rests == 200 && r->g.read(0x140));
    r->g.caches_stuck = false;
    CHECK(r->gpu.lie_down());
    r->g.cores_stuck = true; // they do not come: a reset, and the job that waits runs after it
    CHECK(job(201) == 201);
    r->gpu.get_up();
    CHECK(r->gpu.lies() && r->log.jobs.size() == 200);
    r->gpu.watch(300000000, 500000);
    CHECK(!r->gpu.lies() && r->g.resets == 3 && r->gpu.resets() == 1);
    r->run();
    CHECK(r->log.jobs.size() == 201 && r->log.jobs.back().status == Done && r->result(0, out + 4 * 201) == 201);
    CHECK(r->gpu.lie_down()); // macOS stops meanwhile
    CHECK(job(202) == 202 && r->gpu.halt());
    r->gpu.get_up();
    CHECK(!r->g.read(0x140) && !r->gpu.queued(Vertex) && r->log.jobs.back().status != Done);
}

static void orders() {
    const u32 out = 0x80000;
    for (unsigned gap : {1u, 2u})
        for (u32 order : {0u, (u32)AskSlot, (u32)OneVertexJob}) {
            auto r = std::make_unique<Rig>();
            r->run();
            r->g.gap = gap;
            r->g.idle_status = gap - 1; // both values are right
            r->gpu.set_order(order);
            r->gpu.clock_is(614000);
            const auto a = [&](u32 i) { return r->job(0, i, G77_JOB_WRITE_VALUE, i, Rig::VA + out + 4 * i); };
            r->gpu.submit(Vertex, {.chain = a(1)}), r->gpu.submit(Vertex, {.chain = a(2)});
            CHECK(r->g.s[1].pending == (order != OneVertexJob));
            r->g.step(1), r->g.step(1), r->g.step(1); // takes the first, runs it, takes the second
            CHECK(r->g.loading[1].on == (order != OneVertexJob) && r->result(0, out + 4) == 1 && !r->result(0, out + 8));
            r->gpu.job_interrupt();
            const auto &e = r->gpu.ends(Vertex);
            CHECK(r->log.jobs.size() == 1); // with any order: the slot's registers decide
            CHECK(e.both == (order != OneVertexJob) && e.early == e.both && e.kept == e.both);
            if (e.early) {
                const auto &x = r->gpu.last_early();
                CHECK(x.slot == Vertex && x.number == 2 && x.chain == (u32)a(2) && x.clock_khz == 614000 && x.looks == 3);
                CHECK(x.at[0].status == r->g.idle_status && x.at[2].status == 8 && x.at[2].head == (u32)a(2));
            }
            r->run();
            CHECK(r->log.jobs.size() == 2 && r->log.jobs[1].status == Done && r->result(0, out + 8) == 2);
            CHECK(!e.empty && !e.lost && !r->gpu.active(Vertex));
            // both have really ended before the interrupt is answered
            r->gpu.submit(Vertex, {.chain = a(3)}), r->gpu.submit(Vertex, {.chain = a(4)});
            const u32 early = e.early;
            while (r->g.step(1)) {}
            r->gpu.job_interrupt();
            r->run();
            CHECK(r->log.jobs.size() == 4 && e.early == early && !e.lost);
        }
    {   // a kept job whose interrupt never comes: watch() ends it
        auto r = std::make_unique<Rig>();
        r->g.gap = 1;
        r->gpu.set_order(AskSlot);
        r->gpu.submit(Vertex, {.chain = r->job(0, 1, G77_JOB_NULL, 0, 0)}), r->gpu.submit(Vertex, {.chain = r->job(0, 2, G77_JOB_NULL, 0, 0)});
        r->g.step(1), r->g.step(1), r->g.step(1);
        r->gpu.job_interrupt();
        r->gpu.watch(1000, 500000);
        CHECK(r->log.jobs.size() == 1 && r->gpu.active(Vertex)); // it runs
        while (r->g.step(1)) {}
        r->g.raw = 0;
        r->gpu.watch(2000, 500000);
        CHECK(r->log.jobs.size() == 1); // once is not enough
        r->g.s[1].config ^= 1 << 11; // and no other register is believed
        r->gpu.watch(3000, 500000);
        CHECK(r->log.jobs.size() == 2 && r->log.jobs[1].status == Done && r->gpu.ends(Vertex).lost == 1 && !r->gpu.resets());
    }
    for (u32 order : {u32(FlushAll), u32(Alone), 63u}) { // one job at a time in both slots, each after a flush or not
        auto r = std::make_unique<Rig>();
        r->g.gap = order == 63;
        r->gpu.set_order(order);
        r->g.together = r->g.unflushed = 0;
        for (u32 i = 1; i <= 20; i++)
            r->gpu.submit((Slot)(i / 2 % 2), {.chain = r->job(i % 2, i, G77_JOB_NULL, 0, 0), .as = (uint8_t)(i % 2)});
        r->run();
        CHECK(r->log.jobs.size() == 20 && !r->g.together && !r->g.unflushed == (order != Alone));
        CHECK(r->gpu.flushes().done == (order == Alone ? 0 : 20) && !r->gpu.flushes().given_up);
        if (order == Alone) continue;
        // not into another flush, and its end lets the job start
        r->gpu.flush_start(0, Rig::VA, 4096, false);
        r->gpu.submit(Vertex, {.chain = r->job(0, 21, G77_JOB_NULL, 0, 0)});
        CHECK(!r->gpu.active(Vertex) && r->gpu.flushes().done == 20);
        CHECK(r->gpu.flush_run(1000) == Gpu::Flush::Done && r->gpu.active(Vertex));
        r->run();
        // an MMU that does not answer: a reset, then the job. After a few times no more flushes
        for (u32 i = 1; i <= 5; i++) {
            r->g.mmu_busy = i <= Gpu::MostGivenUp;
            r->gpu.submit(Vertex, {.chain = r->job(0, 21 + i, G77_JOB_NULL, 0, 0)});
            r->gpu.watch(i * 1000, 500000);
            r->run();
            CHECK(r->log.jobs.size() == 21 + i && r->log.jobs.back().status == Done && r->gpu.resets() == (i < 3 ? i : 3));
        }
        CHECK(r->gpu.flushes().given_up == Gpu::MostGivenUp && !r->gpu.dead());
    }
    {   // held: what is there ends, nothing new starts, also not after a reset
        auto r = std::make_unique<Rig>();
        const auto null = [&](u32 i) { return r->job(0, i, G77_JOB_NULL, 0, 0); };
        r->gpu.submit(Vertex, {.chain = null(1)}), r->gpu.submit(Vertex, {.chain = null(2)}), r->gpu.submit(Vertex, {.chain = null(3)});
        r->gpu.hold(true);
        CHECK(!r->gpu.idle());
        r->run();
        CHECK(r->gpu.idle() && r->log.jobs.size() == 2 && r->gpu.queued(Vertex) == 1);
        r->gpu.submit(Fragment, {.chain = null(4)});
        CHECK(!r->g.s[0].pending && !r->g.s[0].active && r->gpu.idle());
        r->gpu.hold(false);
        CHECK(!r->gpu.idle());
        r->run();
        CHECK(r->log.jobs.size() == 4 && r->gpu.idle());
        r->gpu.submit(Vertex, {.chain = r->job(0, 5, 126, 0, 0)}), r->gpu.submit(Vertex, {.chain = null(6)});
        r->gpu.hold(true);
        for (u64 t = 0; t < 2000000; t += 100000) r->run(), r->gpu.watch(t + 1, 500000);
        CHECK(r->gpu.resets() == 1 && r->gpu.idle() && r->gpu.queued(Vertex) == 1);
        r->gpu.hold(false), r->run();
        CHECK(r->log.jobs.size() == 6 && r->log.jobs.back().status == Done);
    }
}

// malum_gpu_order=64: the priority in the slot's configuration, and nothing else, is another one.
static void priority() {
    u32 config[2];
    for (u32 low : {0u, 1u}) {
        auto r = std::make_unique<Rig>();
        r->run();
        r->gpu.set_order(low ? (u32)NoPriority : 0u);
        CHECK(r->gpu.submit(Vertex, {.chain = r->job(0, 1, G77_JOB_WRITE_VALUE, 1, Rig::VA + 0x80004)}) == 1);
        r->g.step(1);
        config[low] = r->g.read(0x1818 + 0x80);
        r->run();
        CHECK(r->log.jobs.size() == 1 && r->log.jobs[0].status == Done && r->result(0, 0x80004) == 1);
    }
    CHECK(config[0] == (config[1] | 8 << 16) && !(config[1] >> 16 & 15), "%#x %#x", config[0], config[1]);
}
// Any order of submits, GPU progress, late interrupts, faults and hangs.
static u64 too_early; // jobs that were reported as done before they had written their value
static u64 random_run(unsigned seed, int count, unsigned gap = 0, u32 order = 0) {
    srand(seed);
    auto r = std::make_unique<Rig>();
    r->g.slow_start = seed & 4;
    r->g.late_report = seed & 8, r->g.repeats = seed & 16;
    struct Want { u32 value; u32 off; int as; bool good; Slot after_slot; u32 after; };
    std::vector<Want> want[2];
    r->g.gap = gap;
    r->gpu.set_order(order);
    r->log.look = [&](const Log::Entry &e) {
        const Want &w = want[e.slot][e.number - 1];
        too_early += e.status == Done && r->result(w.as, w.off) != w.value;
    };
    u64 now = 0;
    int left = count;
    const int trouble = seed % 4; // 0: none
    while (left || r->gpu.queued(Fragment) || r->gpu.queued(Vertex)) {
        now += 1;
        switch (rand() % 8) {
        case 0: case 1: case 2: if (left) {
            const Slot s = (Slot)(rand() % 2);
            const u32 index = 4 + (u32)want[s].size() % 300 + s * 400;
            if (r->gpu.queued(s) >= 60) break;
            const int as = rand() % 2, dice = trouble ? rand() % 100 : 50;
            Want w{(u32)rand() | 1, 0x80000 + ((u32)want[s].size() % 8000 + s * 8000) * 4, as, true, Fragment, 0};
            unsigned type = G77_JOB_WRITE_VALUE; u64 target = Rig::VA + w.off;
            if (dice < 3) type = 99, w.good = false;
            else if (dice < 6) target = 0x5000, w.good = false;
            else if (dice < 8 && trouble > 1) type = 125, w.good = false;
            else if (dice < 9 && trouble > 2) type = 126, w.good = false;
            const Slot o = (Slot)!s;
            // on a job that was given out already and not longer ago than the driver remembers
            if (rand() % 3 == 0 && want[o].size()) { w.after_slot = o; w.after = (u32)want[o].size(); }
            Job j{.chain = r->job(as, index, type, w.value, target), .as = (uint8_t)as, .after_slot = w.after_slot, .after = w.after};
            want[s].push_back(w); // first: it may end inside
            const u32 number = r->gpu.submit(s, j);
            CHECK(number == want[s].size());
            left--;
        } break;
        case 3: case 4: r->g.step(0); break;
        case 5: r->g.step(1); if (seed & 32) { if (r->gpu.lies()) r->gpu.get_up(); else (void)r->gpu.lie_down(); } break;
        case 6: if (r->gpu.idle() && order) r->gpu.hold(rand() % 2); else r->gpu.hold(false);
            if (r->g.raw && rand() % 2) r->gpu.job_interrupt(); break;
        case 7: if (r->g.mmu_raw && rand() % 2) r->gpu.mmu_interrupt(); {
            bool stuck = false; // time passes only when a slot hangs; a job that merely waits its turn is not late
            for (auto &x : r->g.s) stuck |= x.stuck || (x.faulted && !r->g.mmu_raw);
            for (auto &x : r->g.s) stuck &= !x.active || x.stuck || x.faulted;
            if (stuck && !r->g.raw) now += 300000;
            r->gpu.watch(now, 500000);
        } break;
        }
    }
    r->run(); // one that was taken for done may still run
    if (!trouble) CHECK(!r->gpu.ends(Vertex).lost && !r->gpu.ends(Fragment).lost && !r->gpu.resets());
    u32 next[2] = {1, 1};
    std::vector<bool> ok[2] = {std::vector<bool>(want[0].size() + 1), std::vector<bool>(want[1].size() + 1)};
    for (auto &e : r->log.jobs) {
        CHECK(e.number == next[e.slot], "job %u.%u ended out of order", e.slot, e.number);
        next[e.slot] = e.number + 1;
        const Want &w = want[e.slot][e.number - 1];
        if (w.after) CHECK(next[w.after_slot] > w.after, "ran before the job it waits for");
        if (w.after && !ok[w.after_slot][w.after]) CHECK(e.status == Terminated);
        else CHECK((e.status == Done) == w.good || (e.status == Terminated && w.good && r->log.faults.size()) || (e.status == Lost && w.good && r->gpu.resets()), "seed %u job %u.%u status %x good %d", seed, e.slot, e.number, e.status, w.good);
        ok[e.slot][e.number] = e.status == Done;
        if (e.status == Done && want[e.slot].size() - e.number < 300) CHECK(r->result(w.as, w.off) == w.value);
    }
    CHECK(next[0] + next[1] == (u32)count + 2, "%u of %d jobs ended", next[0] + next[1] - 2, count);
    return r->log.jobs.size();
}

int main() {
    tables();
    bring_ups();
    simple();
    rests();
    orders();
    priority();
    u64 jobs = 0;
    for (unsigned seed = 0; seed < 400; seed++) jobs += random_run(seed, 500);
    CHECK(!too_early);
    for (u32 order : {u32(OneVertexJob | AskSlot), u32(AskSlot), 15u, u32(FlushAll), 63u})
        for (unsigned seed = 0; seed < 300; seed++) jobs += random_run(seed, 300, 1 + seed % 2, order);
    CHECK(!too_early, "%llu jobs", (unsigned long long)too_early);
    for (unsigned seed = 0; seed < 100; seed += 4) (void)random_run(seed, 300, 1 + seed / 4 % 2);
    printf("with a gap in JobState and malum_gpu_order=0: %llu jobs taken for done too early\n", (unsigned long long)too_early);
    CHECK(!too_early);
    {   // what a job costs in register accesses
        auto r = std::make_unique<Rig>();
        const u32 a = r->g.reads, b = r->g.writes;
        for (int i = 0; i < 1000; i++) { r->gpu.submit(Vertex, {.chain = r->job(0, 1 + i % 300, G77_JOB_NULL, 0, 0)}); r->run(); }
        printf("register accesses per job, submit to end: %.1f reads, %.1f writes\n", (r->g.reads - a) / 1000.0, (r->g.writes - b) / 1000.0);
    }
    printf("job manager: %llu jobs in 1900 random runs, %s\n", (unsigned long long)jobs, errors ? "FAILED" : "all as expected");
    return errors != 0;
}
